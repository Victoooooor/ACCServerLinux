# accweb Go Backend Audit

Source: `github.com/assetto-corsa-web/accweb` @ commit `c4e4f37` ("feat: Global Entry List #291")
Scope: `/tmp/audit/accweb` — 19 Go files in scope, ~4,782 LOC (excl. generated swagger + vendored frontend).
Auditor goal: decide fork vs greenfield for a Docker-SDK based ACC manager.

---

## 1. Architecture Overview

Layout (Go only):

```
cmd/main.go                          # entrypoint, ~50 LOC
internal/app/                        # HTTP layer (gin)
  server.go                          # router setup + JWT plumbing
  server_auth_middleware.go          # mod/admin role gate
  handler_servers.go                 # /api/servers
  handler_instances.go               # /api/instance/*
  handler_configure.go               # global entrylist/banlist
internal/pkg/cfg/cfg.go              # YAML config loader
internal/pkg/helper/                 # file I/O, UTF-16, MD5, RSA key gen, error wrap
internal/pkg/event/                  # in-process pub/sub
internal/pkg/instance/               # domain model
  instance.go                        # process exec + stdout reader
  loader.go                          # disk -> Instance
  config.go                          # ACC JSON shapes
  livestate*.go                      # in-memory race state
internal/pkg/server_manager/         # registry / lifecycle facade
  service.go
  events/                            # subscribers (logwriter, logparser, callback, windowsadv, globalentrylist)
public/frontend.go                   # embed.FS for SPA assets
docs/docs.go                         # swagger
```

Dependency direction: `cmd -> app -> server_manager -> instance -> {event,helper,cfg}`. `server_manager/events/*` subscribers all `Register(sm)` and stash `sM` as a **package-level singleton** (`logwriter/logwriter.go:23`, `logparser/event.go:11`, `windowsadv/windowsadv.go:9`, `globalentrylist/event.go:13`). Plus a global `var subs []EventFunc` in `internal/pkg/event/pubsub.go:8`. This means:

- Single global event bus, no scoping per instance or test.
- Sub-packages reach back into the manager via the singleton — circular-ish coupling without import cycle. Hard to unit test.

Boundary quality:
- HTTP -> business: clean. Handlers in `handler_instances.go:73-396` only call `h.sm.*` and `srv.*` methods. No SQL/file I/O in handlers.
- Business -> persistence: leaky. `instance.Save()` (`instance.go:151-178`) iterates a hard-coded `map[filename]any` and calls `helper.SaveToPath` directly — no repository abstraction, no transactions, partial-write on mid-loop failure.
- Domain -> transport: leaky in the other direction. `instance.Instance` contains exported `cmd *exec.Cmd` (lowercase, OK) but `Path`, `Cfg`, `AccCfg`, `Live` are all exported pointers handed to gin handlers (`handler_instances.go:42-48`) and JSON-marshaled directly. Mutating the instance via API will race with the log-reader goroutine.
- `Service.GetServers()` (`server_manager/service.go:190-192`) returns the raw internal `map[string]*Instance` to handlers — no defensive copy, no lock. Iteration in `handler_servers.go:59-61` is racy against `addServer`/`delServer`.

Rating: **functional but coarse**. Clear file-per-concern split, but god-objects (`Instance`, global `Service`) and pkg-level singletons hurt testability and reuse.

---

## 2. Process Lifecycle (`instance.go`)

### Start flow (`instance.go:64-97`)

```go
s.lock.Lock(); defer s.lock.Unlock()
if s.IsRunning() { return ErrServerCantBeRunning }
prepareInstanceDir()                  // copy 7 json files into ./cfg
prepareCommandAndArgs()               // wine accServer.exe on linux
prepareCmdLogHandler()                // StdoutPipe + spawn reader goroutine
event.EmmitEventInstanceBeforeStart() // sync, fires subscriber goroutines, joins
s.cmd.Start()
s.Live.SetServerState(ServerStateStarting)
event.EmmitEventInstanceStarted(...)
go s.wait()                           // child reaper
```

### Stop flow (`instance.go:99-119`)

```go
if !s.IsRunning() { return nil }
s.Live.SetServerState(ServerStateStoping)
event.EmmitEventInstanceBeforeStop(...)
s.cmd.Process.Kill()                  // SIGKILL — no SIGTERM grace period
s.Live.ServerOffline()                // wiped before wait() observes exit
```

### Findings

- **No graceful shutdown.** `Stop()` goes straight to `Process.Kill()` (SIGKILL). ACC dedicated server gets no chance to flush. No SIGTERM → SIGKILL fallback, no timeout.
- **Race: Stop() not holding `s.lock`.** `Start` locks but `Stop` does not (`instance.go:99`). Concurrent `Start`+`Stop` from two HTTP requests can race `s.cmd` reassignment vs `cmd.Process.Kill()`. `IsRunning()` (`instance.go:242-244`) reads `s.cmd` without the lock either.
- **Race: SaveInstance handler mutates while running.** `handler_instances.go:169` does `srv.AccCfg = json.Acc` without holding `s.lock`. The log-reader goroutine reads `s.AccCfg.Event.Track` via `ToEIB()` (`instance.go:455-469`) — data race.
- **Zombie handling:** `go s.wait()` (`instance.go:94`, `327-336`) calls `cmd.Wait()` exactly once. Works for one start/stop cycle. But on restart, `s.cmd` is reassigned in `prepareCommandAndArgs()` (`instance.go:347-350`); the old `s.cmd` is just GC'd. If the prior `wait()` already returned, fine. If not, there's a brief window where two reader goroutines may exist. Low risk because `Start` early-returns on `IsRunning()`.
- **No restart-on-crash.** `wait()` only logs the exit and emits `instance_stopped`. The server is dead and stays dead until a human clicks Start.
- **PID tracking:** derived live from `s.cmd.Process.Pid` (`instance.go:121-127`). No PID file. Pre-existing accServer processes from a prior accweb crash are orphans — accweb won't reconnect to them.
- **Signal propagation:** main reacts to SIGINT/SIGTERM (`cmd/main.go:44-49`) and calls `sM.StopAll()`. StopAll spawns one goroutine per instance and `Wait()`s (`server_manager/service.go:85-99`). Each instance.Stop is a SIGKILL — so children die hard. No timeout; if a Stop hangs (it can't, since SIGKILL is non-catchable), the parent waits forever.
- **Process invocation:** `exec.Command("wine", "accServer.exe")` on Linux (`instance.go:338-350`). `cmd.Dir = s.Path`. No env scrubbing, no namespace isolation, no resource limits, no rlimits — just naked exec.

Rating: **fragile**. Adequate for single-user dev box; the racy `IsRunning`/`Stop` and SIGKILL-only are real bugs in multi-admin or container-respawn scenarios.

---

## 3. Log Tailing & Streaming

This is the only piece of "streaming" in accweb — and it never reaches the browser.

### Backend pipeline (`instance.go:352-453`)

1. `StdoutPipe()` on the child (`instance.go:358`).
2. Single goroutine per instance reads via `bufio.NewReader` (`instance.go:363-404`).
3. Optional UTF-16LE BOM detection + decoder transform.
4. 1024-byte chunked reads into a single growing `bytes.Buffer`.
5. `processLinesFromBuffer` (`instance.go:409-435`) splits on `\n`, filters via regexps in `outputFiltersEr` (`instance.go:40-45`), normalizes encoding via `helper.NormalizeEncoding`, then calls `event.EmmitEventInstanceOutput`.

### Where it goes

`event.EmmitEventInstanceOutput` calls `Emmit(...)` which (`pubsub.go:16-29`) **spawns one goroutine per subscriber per event, joined with WaitGroup**. Subscribers:

- `logwriter.handleEvent` → writes line to `logs_<ts>_<id>.log` on local disk (`logwriter.go:60-80`).
- `logparser.handleEvent` → runs 20 regex matchers against the line (`logparser.go:38-63`), mutates `LiveState`.
- `callback.handleEvent` → not subscribed to `instance_output` (filtered by `validEvents` whitelist, `callback.go:16-28`).

### How the UI gets logs

`handler_instances.go:318-334` `GetInstanceLogs` reads the **entire `server.log` file** (`os.ReadFile` of `<path>/log/server.log`) and returns it as a JSON string field. The frontend (`public/src/pages/logs.vue`) calls it once on mount and on each manual "Refresh" click. **No tail, no SSE, no websocket, no chunked transfer, no offset/since param.** For a long-running server with megabytes of log this re-downloads the whole file every refresh.

Note: this reads `server.log` which is **accServer's** native log file, **not** the per-session `logs_<ts>_<id>.log` written by `logwriter`. Two parallel log paths exist.

### Memory bound / backpressure

- `bytes.Buffer` (`instance.go:383`) grows unbounded between newlines. If accServer ever emits a giant line without `\n`, this never flushes. In practice ACC lines are short; not a real risk.
- `LiveState.Chats` is capped to 30 (`livestate.go:391-397`), `History` to 200 (`livestate.go:400-416`). `CarState.Laps` is **unbounded** (`livestate.go:286-303`) — endurance race = unbounded growth, full slice returned in every `/api/instance/:id/live` poll.
- Event bus has **no backpressure**. `Emmit` blocks until all subscribers return. A slow callback HTTP webhook will stall the log reader goroutine (callback has a 100ms timeout default, `callback.go:39-46`, so bounded but synchronous).
- No ring buffer for "last N log lines for newly-connecting UI clients" — because there are no streaming UI clients.

### Quote (the actual streaming primitive)
```go
// instance.go:386-403
for {
    n, err := reader.Read(readBuffer)
    if err != nil {
        if err == io.EOF {
            if buffer.Len() > 0 { s.processBufferedData(&buffer) }
            break
        }
        ...
    }
    if n > 0 {
        buffer.Write(readBuffer[:n])
        s.processLinesFromBuffer(&buffer)
    }
}
```

Rating: **the "log tail" doesn't actually tail to the UI.** Backend captures and parses live; frontend re-fetches the whole file on demand. Effectively zero streaming infrastructure to reuse.

---

## 4. State Persistence

**Filesystem only. No DB.**

- Per-instance directory under `config_path` (configured in `config.yml` → `cfg/cfg.go:25`). Each instance dir contains `accwebConfig.json` (accweb's own metadata) plus 7 ACC config files (`configuration.json`, `settings.json`, `event.json`, etc. — `instance/config.go:5-13`). Encoded **UTF-16LE with BOM** to match Windows accServer expectations (`helper/file.go:18-36`).
- Global state (`global-entrylist.json`, `global-banlist.json`) sits at the root of `config_path` (`server_manager/service.go:294-308`).
- Per-session log files at `<instance>/logs/logs_<ts>_<id>.log`.
- RSA JWT keys at `secrets/token.private` / `secrets/token.public` (`helper/tokens.go:14-98`, `cfg/cfg.go:97-103`).

### Concurrent write

- `Service.lock` is held only for the **map mutation** in `addServer`/`delServer` (`server_manager/service.go:166-188`). It is **not** held for `Save`, `Delete`'s `os.RemoveAll`, or any read.
- `Instance.Save()` writes 8 files sequentially with no fsync, no atomic rename, no rollback (`instance.go:151-178`). Power loss mid-loop = corrupted instance.
- Two concurrent `POST /api/instance/:id` calls will race on disk write (the handler reads then writes `srv.AccCfg` with no lock — see §2).
- `globalentrylist/event.go:43` writes `entrylist.json` from a subscriber goroutine **while** accServer is reading it at startup — works only because event fires `before_start` and `cmd.Start()` happens after the bus drains. Tight but correct.

Rating: **file-based, single-writer assumption baked in**. Fine for one operator, dangerous for concurrent edits or crash recovery.

---

## 5. Concurrency Patterns

### Primitives used
- `sync.Mutex` × 3 — `Instance.lock`, `CarState.drvLock`, `Service.lock`, global `event.lock`
- `sync.RWMutex` × 2 — `LiveState.carsLock`, `LiveState.connLock`
- `sync.WaitGroup` × 3 — StopAll, event bus Emmit, callback fan-out
- `sync.Map` × 1 — `logwriter.lm` (instance-id → *os.File)
- Channels: **none** for control flow. Only `signal.Notify` channel in `cmd/main.go:44`.
- `context.Context`: **zero usage anywhere** (`grep -rn "context.Context"` returns nothing; no `context.Background()` or `context.TODO()`). HTTP handlers don't propagate `c.Request.Context()` into any downstream call.

### Goroutine inventory

| Where | Lifetime | Exit path | Risk |
|---|---|---|---|
| `cmd/main.go:42` `go app.StartServer` | program | never (blocks on r.Run) | OK |
| `instance.go:94` `go s.wait()` | one per Start | exits when child dies | OK |
| `instance.go:363` reader goroutine | one per Start | exits on EOF/error from StdoutPipe | OK; tied to `wait()` |
| `pubsub.go:21` per-subscriber per-event | brief | exits when handler returns | unbounded fan-out per event |
| `server_manager/service.go:89` StopAll | brief | exits on stop completion | OK |
| `callback.go:76` per-client per-event | brief | exits on HTTP done/timeout | bounded by 100ms timeout |

### Leak risk

- **Event bus goroutines:** `Emmit` spawns `len(subs)` goroutines per event and `wg.Wait()`s them. With 5 subscribers and a busy server, dozens of goroutines/sec — not a leak, but wasteful (could be sequential since it joins anyway).
- **Reader goroutine survival:** the reader goroutine captures `s.cmdOut` at start. If `s.cmd` is reassigned by a racing `Start` (suppressed by IsRunning check + Start's lock), the old reader still has the old pipe — fine, EOF cleans it up.
- **Recovery panic in only one place:** `logparser.processLine` defers a `recover()` (`logparser.go:39-47`). A panic in any other goroutine (reader, callback, eventbus) **crashes the entire process**. Gin recovers HTTP handlers but not background goroutines.

### Channels-not-used smell
Classic Go idiom would use a `chan []byte` from reader → fan-out, with a `context.Context` for shutdown. accweb uses globals + sync primitives + per-event goroutines instead. Works, but anti-idiomatic.

Rating: **anti-idiomatic but mostly correct.** No obvious leaks. Several race conditions identified above. Zero context propagation is a serious smell for a long-running service that does HTTP calls (callbacks), file I/O, and process management.

---

## 6. Polling vs Event-Driven

**Polling. End-to-end.**

### Frontend (Vue + axios, no websocket/SSE/EventSource — grep confirms zero usage):

| Page | Polling | Endpoint |
|---|---|---|
| `overview.vue:101,129` | `setTimeout(...10000)` recursive | `GET /api/servers` every 10s |
| `logs.vue` | manual button only | `GET /api/instance/:id/logs` (whole file) |
| `server.vue` | none, single fetch on mount | `GET /api/instance/:id` |

There **is** a live-state endpoint `GET /api/instance/:id/live` (`handler_instances.go:383-396`) returning the full `LiveState` (cars + laps + chats + history), but no Vue page in this repo polls it. Likely consumed by external tools or a removed live-view component.

### Backend has an event bus (`internal/pkg/event/`) and emits 15+ event types, but **no event ever leaves the process**:
- `logwriter` → disk
- `logparser` → in-memory state
- `windowsadv` → exec PowerShell
- `globalentrylist` → file write
- `callback` → outbound HTTP POST to user-configured URLs (`cfg/cfg.go:68-79`)

So the only **push** mechanism is **server-to-third-party HTTP callbacks** (`callback.go:57-71`), not server-to-browser.

### Cost
- `GET /api/servers` every 10s × N admin tabs. Cheap (in-memory map iteration, no disk hit per request — see `handler_servers.go:56-64`).
- `GET /api/instance/:id/live` returns the entire LiveState including unbounded `Cars[*].Laps`. Endurance race → response payload grows linearly. Polling this every few seconds is expensive at scale.
- `GET /api/instance/:id/logs` reads the entire log file. Hours-long server → multi-MB JSON-encoded payload on every click.

Rating: **poll-only**. No push infra in repo. Anything realtime needs new SSE/WS layer.

---

## 7. Test Coverage

```
$ find /tmp/audit/accweb -name '*_test.go'
internal/pkg/instance/loader_test.go     # only test file
```

**1 test file. 1 test function. 32 lines.** Total Go LOC ~4,782 (excl. swagger/embed). That's **0.7% test-to-code ratio**.

| Package | Has tests? |
|---|---|
| `cmd` | no |
| `internal/app` | no |
| `internal/pkg/cfg` | no |
| `internal/pkg/event` | no |
| `internal/pkg/helper` | no |
| `internal/pkg/instance` | yes (1 happy-path) |
| `internal/pkg/server_manager` | no |
| `internal/pkg/server_manager/events/*` | no |

### Test quality

`internal/pkg/instance/loader_test.go:13-31`:
- Single happy-path: load a fixture dir, assert ID + server name + MD5.
- Uses `testify/assert`.
- Not table-driven.
- No mocking, no interface use (concrete `LoadServerFromPath` only).

### Running the tests
```
$ go test ./...
public/frontend.go:5: cannot embed directory dist: contains no embeddable files   # build artifact missing → app/cmd packages fail to compile
FAIL  github.com/.../cmd  [setup failed]
FAIL  github.com/.../internal/app  [setup failed]
FAIL  github.com/.../public  [setup failed]
--- FAIL: TestLoadServerFromPath
    loader_test.go:18: open test_data/accweb_old_config_dir: no such file or directory
    [panic on nil instance]
FAIL  github.com/.../internal/pkg/instance
```

The lone test is **broken in HEAD** — the fixture dir `internal/pkg/instance/test_data/accweb_old_config_dir` is **not committed** (no `test_data` dir exists). Test panics on nil deref at `loader_test.go:24`. **CI cannot be running this**. Workflows (`.github/workflows/build-and-release.yaml`) only build releases on tag push, no test step.

Rating: **effectively zero test coverage**. The one test is committed broken. No CI gate.

---

## 8. Idiomatic Go

### Acceptable
- Package names short and lowercase (`cfg`, `app`, `instance`, `helper`).
- Error sentinels declared as package vars (`ErrServerCantBeRunning` etc., `instance.go:34-46`).
- `errors.Is` used in handler error switching (`handler_instances.go:198, 225, 229`).
- `defer f.Close()` consistently in helper.
- `fmt.Errorf` with `%w` once (`instance.go:196`).

### Non-idiomatic / smelly

| Issue | Location | Comment |
|---|---|---|
| `package event` global state | `pubsub.go:7-8` | `var lock` + `var subs` — singleton anti-pattern |
| Subscriber `var sM` singletons | `logwriter.go:23`, `logparser/event.go:11`, `windowsadv.go:9`, `globalentrylist/event.go:13`, `callback.go:29` | mutable package-level handle to manager |
| `Emmit` (typo of "Emit") | every event func | spelling propagated through entire API |
| `Stoping` (typo of "Stopping") | `livestate.go:17` `ServerStateStoping` | wire-format typo, hard to fix |
| `io/ioutil` (deprecated since Go 1.16) | `helper/file.go:10, 191`, `helper/tokens.go:9, 86, 91` | should be `os.ReadDir` / `os.WriteFile` |
| Zero `context.Context` usage anywhere | whole repo | no cancellation, no timeouts propagated; outbound HTTP in `callback.process` uses no ctx (`callback_client.go:57-71`) |
| Exported `Cmd`/`cmdOut` mixed concerns | `instance.go:48-58` | god struct: config + state + process + mutex |
| `interface{}` / `any` for callback maps | `instance.go:160-169`, `loader.go:26-34` | typed alternative would be safer |
| `os.WriteFile(..., 0655)` perm bits | `helper/file.go:107, 121` | likely meant `0644` |
| Globals via `var skipWine bool` + `SkipWine()` getter | `cfg/cfg.go:19, 115-117` | hidden config state |
| `bytes.IndexByte` in tight loop, repeated `buffer.Bytes()` | `instance.go:409-435` | could use `bufio.Scanner` instead |
| `Service.GetServers()` returns internal map | `service.go:190-192` | no defensive copy; concurrent iteration unsafe |
| `logrus` everywhere, no slog | all packages | not "wrong" but pre-1.21 style |
| `os/exec.Command` w/ no `CommandContext` | `instance.go:347`, `windowsadv/helpers.go:14, 20, 38, 44` | no shutdown timeout |
| Pointer to bool as enable flag | `callback_client.go:36`, `cfg/cfg.go:75` | `*bool` to differentiate "unset" from `false` — workable but ugly |
| Auth: passwords compared with `==` | `server.go:209-211` | not constant-time, timing-attack vulnerable. Also: a single string is **the** identity (no users) |
| `LiveState` exports fields used both as JSON shape and mutated under lock | `livestate.go:28-46` | invariant: callers must hold the right lock; not enforced. e.g. `ServerOffline()` calls `PurgeCar` which **re-locks** `carsLock` while holding it (`livestate.go:257-269` → `250-255`) — **deadlock waiting to happen** if `carsLock` is non-reentrant (sync.Mutex is not reentrant). Actually `connLock.Lock()` then iterates `l.Cars` without `carsLock`, *then* `PurgeCar` takes `carsLock` — works because Go's `sync.Mutex` is per-mutex, not reentrant. But the iteration of `l.Cars` outside `carsLock` is a race. |

Rating: **non-idiomatic**. Works but reads like Go ~1.10 with patches. The absence of `context.Context` and the heavy singleton use are the most damaging.

---

## 9. Dependency Health

`go.mod` (`go 1.23.0`, toolchain `go1.24.2`):

Direct deps (8):
| Dep | Version | Health |
|---|---|---|
| `github.com/appleboy/gin-jwt/v2` | v2.10.3 | active, ~1.6k stars |
| `github.com/gin-contrib/cors` | v1.7.5 | active |
| `github.com/gin-gonic/gin` | v1.10.0 | active, the standard |
| `github.com/sirupsen/logrus` | v1.9.3 | **soft-maintenance** since 2020; recommended replacement: `log/slog` (stdlib, Go 1.21+) |
| `github.com/stretchr/testify` | v1.10.0 | active |
| `github.com/swaggo/swag` | v1.16.4 | active |
| `golang.org/x/text` | v0.24.0 | stdlib-adjacent |
| `gopkg.in/yaml.v3` | v3.0.1 | **maintenance mode** since 2023, replaced by `go-yaml/yaml` v4 (still rare) and `goccy/go-yaml` (perf) |

Transitive (notable):
- `golang-jwt/jwt/v4` v4.5.2 — v4 is **superseded** by v5. v4 had CVEs (CVE-2024-51744 etc.). Indirect via `appleboy/gin-jwt`.
- `bytedance/sonic` v1.13.2 — gin's JSON accelerator, fine.
- All `x/*` versions current as of early 2025.

### Heavyweight-vs-stdlib

- `gin` itself is heavy for the actual route count (~20 endpoints). `net/http` + a small mux (chi/echo lite) would do. Not worth replacing now.
- `logrus` → `log/slog` is a viable swap, less weight.
- `gin-jwt/v2` could be replaced by a 50-line middleware using `golang-jwt/v5` directly. The current wrapper is more code than it saves.
- `swag` is build-time only (swagger generation), fine.

### Update timestamps (last release visible from versions): everything is from 2024-Q4 / early 2025. No abandoned-in-2018 horrors.

Rating: **healthy**. One deprecated transitive (`jwt/v4`) and two soft-maintenance directs (`logrus`, `yaml.v3`). Nothing toxic.

---

## 10. Buildability

### Dockerfile (`/tmp/audit/accweb/Dockerfile`)

```
FROM golang:1.24-bookworm AS builder
... apt install nodejs build-essential zip ...
COPY . /accweb_src
RUN sh build/build_release.sh ${VERSION}      # builds frontend AND backend (both windows+linux), zips
RUN unzip ... && mv ... /accweb

FROM alpine:3.18
RUN apk add --no-cache gettext wine ca-certificates
COPY --from=builder /accweb/accweb /accweb/accweb
COPY --from=builder /accweb_src/build/docker/* /accweb/
ENV ACCWEB_HOST=... ACCWEB_ADMIN_PASSWORD=weakadminpassword ...
ENTRYPOINT ["sh", "/accweb/docker-entrypoint.sh"]
CMD ["start"]
```

- **Multi-stage:** yes (builder + alpine runtime).
- **Default passwords baked into ENV.** "weakadminpassword" / "weakmodpassword" / "weakropassword" — if user forgets to override they ship with **literally those passwords as production creds**. Major footgun.
- **alpine 3.18:** released 2023-05, **EOL** since 2025-05. Should be 3.20+.
- **Pinned wine version: none** (`apk add wine` floats). Wine has historically broken ACC dedicated server.
- **CGO_ENABLED=0**, `-ldflags "-s -w"` (`build/build_release.sh`). Static binary, no debug syms.
- **Image size:** alpine + wine + ca-certs ≈ 200–400MB depending on wine pull. Wine is the heavy.
- **Reproducibility:** weak. `apt-get install nodejs="${NODE_MAJOR}.*"` floats minor. No `go.sum` verification flag explicit (Go does it implicitly). `npm i` not `npm ci` in `build_release.sh` — non-reproducible frontend.
- **Build args:** `VERSION` (used as ldflag substituent in Vue end.vue), `COMMIT` (build script reads from git).
- **Frontend embedded** via `embed.FS` in `public/frontend.go`. Currently `dist/` is empty in checkout → `go test ./...` fails (`public/frontend.go:5: cannot embed directory dist: contains no embeddable files`). Build script populates dist before `go build`.

### CI (`.github/workflows/`)

Two workflows, both trigger on **tag push only**:
1. `build-and-release.yaml`: `go-version: '^1.21.0'` (lags behind `go.mod`'s 1.23). Runs `./build/build_release.sh` then attaches zip to GH release. **No `go test`. No lint. No vet.**
2. `build-and-push-docker.yaml`: Docker buildx multi-arch push. Same no-test.

No PR CI, no test gate, no lint gate. README still shows a CircleCI badge (`README.md:4`) pointing to a dead config.

Rating: **builds, but reproducibility and security defaults are poor**. CI is a release-only conveyor with zero quality gates.

---

## 11. Hot Paths for Docker-SDK Fork

If pivoting from `exec.Command("wine", "accServer.exe")` to spawning containers via Docker SDK:

### REUSABLE (worth lifting wholesale)

- `internal/pkg/instance/config.go` — all ACC JSON shapes (`ConfigurationJson`, `SettingsJson`, `EventJson`, `EventRulesJson`, `EntrylistJson`, `BopJson`, `AssistRulesJson`, `SessionSettings`, `EntrySettings`, `DriverSettings`, `BopSettings`). 200 lines of well-typed structs matching accServer's spec. **Direct copy.**
- `internal/pkg/helper/encoding.go` — UTF-16LE/CP1252 normalization (`NormalizeEncoding`). Specific to accServer's mixed-encoding stdout. **Direct copy.**
- `internal/pkg/helper/file.go` `Encode`/`Decode` — UTF-16LE-with-BOM JSON, required by accServer to read its config files. **Direct copy.** (drop the `ioutil` stuff.)
- `internal/pkg/server_manager/events/logparser/logparser.go` — 20 regex matchers for accServer stdout → typed LiveState mutations. Domain knowledge worth keeping. **Direct copy + add tests.**
- `internal/pkg/instance/livestate*.go` — CarState/DriverState/LapState/ServerHistory model. **Direct copy**, but rip out the embedded locks and re-design (see §5).
- HTTP routing layout (`internal/app/server.go:100-155`) — endpoint inventory is sensible. **Reuse as spec, rewrite implementation.**
- Auth role split (Admin/Mod/RO) and middleware shape (`server_auth_middleware.go`). **Reuse concept**, replace impl (constant-time compare, real user model).
- `internal/pkg/event/events.go` event shape definitions (typed events with `EventBase`). **Reuse types**, replace pub/sub.

### NEEDS-REWRITE

- `internal/pkg/instance/instance.go` — entire process layer (`Start`, `Stop`, `wait`, `prepareCmd*`, `cmd *exec.Cmd`). Replace with Docker SDK calls (`ContainerCreate` / `ContainerStart` / `ContainerLogs` / `ContainerStop` / `ContainerWait`). The log-reader goroutine becomes `client.ContainerLogs(ctx, id, ContainerLogsOptions{Follow: true, Stdout: true, Stderr: true})`. Docker's `Wait()` returns a channel — context cancellation built-in. **Net code reduction**.
- `internal/pkg/server_manager/service.go` — singleton + raw map. Replace with proper repository pattern, use `context.Context`, return defensive copies, lock at the right granularity.
- `internal/pkg/event/pubsub.go` — replace globals with a `*Bus` injected through constructors. Consider replacing the WaitGroup fan-out with a buffered channel per subscriber (true async).
- `internal/app/server.go` JWT setup — replace `gin-jwt/v2` (which forces a global middleware singleton) with thin custom JWT using `golang-jwt/v5` + per-request `context.Context`.
- `internal/pkg/server_manager/events/windowsadv/*` — entire package is Windows-only `netsh`/`PowerShell` shell-out. **Drop or rewrite as Docker resource limits** (`--cpuset-cpus`, `--cpu-shares`, ports via `PortBindings`).
- `internal/pkg/helper/tokens.go` — RSA keygen at startup. Fine logic but `io/ioutil` + `logrus.Fatal` on every error. **Rewrite** with proper error returns.

### DROP

- `internal/pkg/server_manager/events/logwriter/logwriter.go` — Docker captures stdout for free (`docker logs <container>`, or programmatic via SDK). No reason for accweb to maintain its own log-file mirror.
- `internal/pkg/server_manager/events/windowsadv/*` — Windows-only, dies the moment you go container-native.
- The "skip_wine" config flag (`cfg/cfg.go:19, 23, 115-117`, `instance.go:342-345`) — no wine in Docker SDK world (use a Linux-native accServer container).
- `cmd.Dir` / `cfg/` subdir copy dance in `instance.prepareInstanceDir()` (`instance.go:298-325`) — replace with Docker bind-mount or named volume.
- MD5-sum tracking of `accServer.exe` (`server_manager/service.go:101-140`, `instance.go:203-218`) — meant to detect manual updates of the .exe in the user-managed folder. With container images, image digest replaces this entirely. **Drop.**
- `Settings.AdvWindowsCfg`, `EnableAdvWinCfg`, `CpuPriority`, `CoreAffinity` (`instance/config.go:69-81`, all `windowsadv/*`) — Windows-specific. **Drop.**
- `loader.go` backward-compat migration block (`loader.go:62-83`) — accweb-specific legacy schema upgrade. Not relevant to greenfield. **Drop.**
- `internal/pkg/server_manager/events/callback/*` — only useful if you have external integrations relying on accweb's exact callback contract. For greenfield, replace with a generic webhook system (or skip until needed).
- `frontend.go` embed — frontend is Vue 2 (`public/src/` shows Vue 2 SFCs). Likely rewriting frontend anyway, so the embed plumbing is throwaway.

---

## 12. Code Quality Grade

### Grade: **C-**

#### Justification

Positives:
- Reads cleanly file-by-file; small files, single responsibility per file.
- Domain modeling for ACC config is thorough and correct (the `config.go` types are the most valuable artifact).
- Log parser regex set encodes hard-won knowledge of accServer output format.
- No outright disasters (no SQL injection — no SQL; no command injection in user-facing paths since exec args are hard-coded).

Negatives:
- **Effectively zero tests.** One test, broken at HEAD, no CI gate. Cannot safely refactor.
- **Zero `context.Context`** — disqualifying for any modern Go service that does I/O.
- **Multiple unfixed data races** identified (Stop without lock, SaveInstance mutation under live reader, GetServers map exposure).
- **Singletons everywhere** — global `subs`, package-level `var sM` in 5 subscriber packages. Test isolation impossible.
- **Default-password footgun** in Dockerfile.
- **No graceful shutdown** (SIGKILL only on Stop).
- **Polling-only UI** — no streaming infra to inherit; logs endpoint re-downloads whole file.
- Wire-format typos (`Stoping`, `Emmit`) frozen into the API surface.

### Fork or greenfield?

**Greenfield, lifting specific files.**

Forking buys you ~5 days of plumbing (router, JWT middleware, config loading, file layout). Greenfield costs you those same 5 days. What forking **costs** you:

1. Inheriting the singleton event bus + 5 `var sM` subscribers — every cross-cutting concern (logging, parsing, callbacks, Win FW, global lists) reaches into the manager. To replace `instance.go`'s process layer, you also have to retrofit all 5 subscribers to use a non-singleton bus.
2. Inheriting `Instance` as a god-struct with `*exec.Cmd` welded into the same lock-discipline as live race state.
3. Inheriting zero tests, so every change is blind.
4. Inheriting Stoping/Emmit/AdvWinCfg in the JSON wire format — you either freeze them forever or break clients.
5. Inheriting the password=identity auth model.

What you **want** from this repo:
- `internal/pkg/instance/config.go` (ACC JSON shapes).
- `internal/pkg/server_manager/events/logparser/logparser.go` (regex matchers).
- `internal/pkg/helper/encoding.go` + the UTF-16LE Encode/Decode pair.
- HTTP endpoint contract as a spec to match (for UI compat).
- The live-state model shape (cars/drivers/laps) — re-implement with cleaner locking.

Estimate: copying those four files + reimplementing the rest greenfield is **faster and safer** than forking 4,782 LOC of singleton-laced Go with no tests.

**Recommendation: greenfield with surgical extraction.**
