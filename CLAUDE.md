# CLAUDE.md — project context for AI assistants

Self-hosted Assetto Corsa Competizione (ACC) dedicated-server stack on
Linux. C++ controller spawns per-instance ACC containers (Wine +
accServer.exe) via the Docker Engine API, each paired with an
`acc-wake-proxy` UDP-NAT sidecar (Go) for wake-on-packet sleep. The
original lazytainer-based wake-on-packet design has been retired; see
`docs/design-instance-bridge-wake-proxy.md`. React SPA for management.

## Core constraint that drives every decision

**Kunos ships ACC dedicated server as a Windows-only binary**. No Linux
build exists (`docs/audit-codebase.md` and `docs/audit-security.md`
explain the alternatives we rejected). Every ACC instance container
runs accServer.exe under Wine. Don't propose "just port it" or "find
the Linux variant" — both have been investigated and dismissed.

## What's in this repo

```
ACCServerLinux/
├── controller/        C++20 + Drogon backend (HTTP/WS + Docker SDK)
├── web/               React 18 + Vite + TS SPA
├── acc-server-wine/   per-instance container image (Wine + accServer)
├── docker/            compose stack (controller + Tecnativa proxy)
├── scripts/           smoke-test.sh, future helpers
├── docs/              architecture + 3 accweb audits (UX/security/code)
├── server/            gitignored — SteamCMD writes accServer.exe here
└── README.md          operator-facing build + deploy guide
```

## Architecture in one paragraph

The **controller** (always-on, in one container) talks to the **Docker
Engine API via a Tecnativa socket-proxy** with a verb allowlist. To
create an ACC instance it: allocates a port pair, writes 7 JSON config
files to `$ACC_CFG_HOST_PATH/<uuid>/`, calls `containers/create` for the
`acc-wake-proxy` sidecar on the `acc-instances` bridge (sidecar owns
the published host port), then calls `containers/create` for an
`acc-server-wine:latest` instance container on the same bridge with the
cfg dir bind-mounted RW. The sidecar pauses the ACC container when idle
(via a token-gated `/api/internal/instances/<id>/pause` callback to the
controller) and unpauses on the next inbound non-probe UDP packet. The
lobby-keepalive feature (opt-in via `CONTROLLER_LOBBY_KEEPALIVE_ENABLED`)
adds a per-instance `netholder-<id>` pause container + a one-shot
`acc-iptables-init` container that installs an OUTPUT DNAT rule
redirecting Kunos lobby TCP into the wake-proxy, so paused instances
stay listed in the in-game lobby. The full architecture (topology
diagram, lifecycle flows, SQL schema) is in `docs/architecture.md`; the
full byte-level protocol map is in `docs/server-roundtrips.md`.

## Controller code map (`controller/src/`)

Each feature is an **OBJECT library** in its own subdir composed into
`controller_core` STATIC via `controller/CMakeLists.txt`. Test binaries
live in mirrored subdirs under `controller/tests/`.

| Subdir | OBJECT lib | Owns |
|---|---|---|
| `api/health/` (in `api/health.{hpp,cpp}` — no own subdir) | linked into `controller_core` directly | `/health` |
| `api/instances/` | `controller_api_instances` | DTO + InstanceService + 10 REST handlers for instance CRUD + lifecycle |
| `api/audit/` | `controller_api_audit` | `GET /api/audit` (admin-only) with filters + pagination |
| `auth/` | `controller_auth` | bcrypt password, sessions, RBAC middleware (RequireAuth, RequireRole<Role>), login rate-limit, audit, TOTP, login/logout/me/users/totp endpoints |
| `db/` | `controller_db` | sqlite3 Connection + Statement (move-only RAII), Migrator, repositories (users, sessions, audit, login_attempts, instances) |
| `docker/` | `controller_docker` | Docker Engine API v1.43 client (drogon::Task coroutines), typed DTOs, LogStreamParser for multiplexed log frames |
| `instance/` | `controller_instance` | 7 ACC JSON config structs (settings/configuration/event/eventRules/entrylist/assistRules/bop), JSON (de)serializers, atomic write+read of cfg dir |
| `lazytainer/` | `controller_lazytainer` | SidecarManager — spawns the `acc-wake-proxy` container per instance (directory name is historical; image is `acc-wake-proxy`, not lazytainer, since the de-host-net redesign) |
| `log/` | `controller_log` | 20 std::regex matchers ported from accweb's logparser.go; emits typed LogEvent variant |
| `ws/` | `controller_ws` | InstanceEventBus (per-instance pubsub with 1000-event ring buffer), BusRegistry, LogTailer coroutine, WebSocketController at /ws/instance/{id}/logs |
| `wiring/` | linked into `controller_core` directly | bootstrap helpers (parseLogLevel, seedFirstAdminIfNeeded, ensureDbParentDir, SPA fallback handler) |
| `config.{hpp,cpp}` | linked into `controller_core` directly | env → ControllerConfig parsing |
| `main.cpp` | `controller` binary | wires everything; coordinator only, no business logic |

Tests follow the same layout. 233/233 ctest currently green.

## Web code map (`web/src/`)

```
api/              fetch wrappers per domain (auth, instances, audit, client)
components/       RequireAuth, RequireRole, StatusBadge, ConfirmDialog,
                  InstanceConfigForm (the 8-tab RHF+zod monster), ui/<shadcn>
hooks/            useAuthBootstrap, useInstanceLogs (WS w/ backoff reconnect)
layouts/          AppLayout (sidebar + topbar + Outlet, role-aware nav)
pages/            LoginPage, DashboardPage, CreateInstancePage,
                  InstanceDetailPage, UsersPage, AuditLogPage, NotFoundPage
schemas/          zod schemas mirroring backend's ACC config structs
                  (settings, configuration, event, eventRules, entrylist,
                  assistRules, bop, instance.ts combines all 7)
stores/           Zustand authStore (user, isLoading, ROLE_RANK, roleAtLeast)
types/            inferred TS types from zod schemas
data/             TRACKS, CAR_GROUPS, FORMATION_LAP_TYPES lookup tables
lib/              format helpers
```

Bundle: ~588KB JS / ~177KB gzipped. Code-splitting not done yet.

## Build commands

```bash
# Full build via Docker (what production uses)
cd docker && docker compose up -d --build

# Local C++ dev
cd controller && cmake -S . -B build -G Ninja && cmake --build build
ctest --test-dir build                       # 233 tests

# Local web dev
cd web && npm install && npm run dev         # :5173, proxies to :8080
npm run typecheck && npm run lint && npm run build

# End-to-end test against live stack
bash scripts/smoke-test.sh                   # expect 15/15 PASS
```

## Conventions that matter

### C++

- **OBJECT library per feature** in `src/<feature>/CMakeLists.txt` with
  PUBLIC include dir `../` so other code addresses headers as
  `feature/header.hpp`. Compose into `controller_core` via the root
  CMakeLists. Never put business logic in `main.cpp`.
- **`acc::` is the project namespace**. Each feature gets a subnamespace
  (`acc::docker`, `acc::auth`, `acc::api::instances`, etc.).
- **Coroutines everywhere I/O happens**: `drogon::Task<T>` for HTTP and
  Docker API calls, propagated through the call graph.
- **Repository pattern** for DB access — concrete repos in
  `db/repositories/`, take `Connection&` as first arg, prepared
  statements only, `std::optional` for not-found, exceptions for
  genuine errors.
- **Test seam via extracted interfaces** (e.g. `IDockerClient`,
  `ISidecarManager`, `LogStreamer`) — production code wraps the
  concrete class in an adapter; tests pass a fake. Don't add virtual
  methods to the concrete classes themselves.
- **Strict warnings on**: `-Wall -Wextra -Wpedantic -Wshadow
  -Wconversion -Wsign-conversion -Wnull-dereference -Wdouble-promotion
  -Wformat=2`. Drogon headers marked SYSTEM to suppress its own noise.
- **JSON via jsoncpp** (Drogon's bundled choice). Free `toJson` /
  `fromJson` functions per struct, `acc::instance::JsonSchemaError` on
  malformed input.
- **One pattern for HTTP errors**: `acc::auth::makeJsonError(code,
  message)` returns `{"error": "..."}`. Used everywhere.

### TypeScript / React

- **All forms = react-hook-form + zod**, schemas in `web/src/schemas/`,
  defaults extracted to siblings so HMR/fast-refresh doesn't break.
- **Server state via TanStack Query**, client state via Zustand. Don't
  put server state in Zustand.
- **`@/*` path alias** maps to `web/src/*`.
- **shadcn/ui components** in `web/src/components/ui/`. Added by hand
  (not `npx shadcn add`) so we don't accidentally touch package.json.
  Same `radix-ui` umbrella + Tailwind v4 + `cn()` helper as the official
  template.
- **No `any` in production code.** Inferred types from zod schemas.

### Git

- **Conventional commits** (`feat`, `fix`, `chore`, `docs`, scoped).
- Subject ≤ 72 chars; bodies wrap at ~76; bullet WHY not just WHAT.
- `Co-Authored-By: Claude Opus 4.7 (1M context)
  <noreply@anthropic.com>` trailer on AI-generated commits.

### Docker

- `docker/compose.yml` runs **only the always-on infrastructure**
  (controller + socket-proxy). ACC instance containers, wake-proxy
  sidecars, and (under keepalive) the netholder + iptables-init
  containers are spawned dynamically by the controller via Docker API,
  NOT in compose.
- **Same-path bind mounts** for `$ACC_BINARY_HOST_PATH` and
  `$ACC_CFG_HOST_PATH`: `host_path:host_path` (not `host:container`).
  Required because controller emits bind specs verbatim and Docker
  daemon resolves them on the host.
- **Tecnativa socket-proxy** verb allowlist: CONTAINERS, POST, PAUSE,
  IMAGES, VOLUMES, NETWORKS, INFO, VERSION, PING. EXEC + BUILD denied.
  Socket-proxy itself is NOT `read_only` (its entrypoint writes
  `haproxy.cfg` from env vars).
- **`network: host` on the `controller` build** so apt + npm can reach
  public mirrors from inside the image build.

## Recurring gotchas

Things that have bitten us already — don't re-discover.

1. **CMake `pkg_check_modules` imported targets don't propagate across
   sibling subdirs.** Declare `PkgConfig::OATH` in the root
   `controller/CMakeLists.txt` so `src/auth/` and `tests/auth/` can
   both link it.
2. **CMake's `FindSQLite3` is inconsistent across versions.** Debian 12
   (cmake 3.25) doesn't always export `SQLite3::SQLite3`. The root
   CMakeLists defines a defensive INTERFACE IMPORTED alias if missing.
3. **`RUN --mount=type=cache` needs BuildKit.** Compose's legacy build
   wrapper rejects it. Dockerfile avoids `--mount=type=cache`.
4. **Build context must be repo root** (`docker/compose.yml` →
   `context: ..`) so the multi-stage Dockerfile can COPY both
   `controller/` and `web/`.
5. **Same-path bind mounts** (`$X:$X`) are mandatory for any path the
   controller will hand to the Docker daemon in a bind spec.
6. **`acc-server-wine` and `acc-wake-proxy` images each need a
   `:latest` tag** for the controller defaults to find them. After
   `docker build -t acc-server-wine:dev acc-server-wine/`, also
   `docker tag acc-server-wine:dev acc-server-wine:latest`. Same for
   `acc-wake-proxy:dev → acc-wake-proxy:latest`. Lobby-keepalive
   additionally needs `acc-iptables-init:latest`.
8. **`step()` in `scripts/smoke-test.sh` runs the callee in a `$()`
   subshell** — variable assignments don't propagate to parent. Pull
   IDs from response files in parent scope.
9. **Drogon's async logger doesn't flush to `docker logs`** in some
   container configurations. Don't rely on `docker logs <controller>`
   for debugging; check HTTP response bodies (500s include the
   exception message) or the `LogPath` from `docker inspect`.
10. **Container instance label key** is `acc.controller.instance_id`,
    NOT `acc-instance`. Filter docker ps by the right key.

## Test inventory

```
3   smoke              tests/smoke_test.cpp
20  instance config    tests/instance/config_test.cpp
33  log parser         tests/log/parser_test.cpp
21  Docker API client  tests/docker/client_test.cpp
18  DB + migrations    tests/db/{migrations,users_repo,instances_repo}_test.cpp
23  auth (excl. TOTP)  tests/auth/{password,session,rate_limit,endpoints}_test.cpp
12  TOTP               tests/auth/totp_test.cpp
24  lazytainer         tests/lazytainer/sidecar_test.cpp
38  instance CRUD      tests/api/instances/{dto,service,handlers}_test.cpp
6   audit endpoint     tests/api/audit/handlers_test.cpp
32  WS log streaming   tests/ws/{event_bus,bus_registry,log_tailer,logs_controller}_test.cpp
3   instance config    tests/api/instances/service_test.cpp (password merge)
────
233 total, all green
```

End-to-end happy path covered by `scripts/smoke-test.sh` (15 steps,
PASS 15 / FAIL 0 / SKIP 0 on a properly configured host).

## Known follow-ups (not blocking ship)

- ACC instance image tag should be env-configurable
  (`CONTROLLER_ACC_IMAGE`), wired through `ControllerConfig` →
  `InstanceService::Dependencies::accImage`. Currently hardcoded
  `acc-server-wine:latest`.
- Multi-IP Kunos coverage: `acc-iptables-init` installs one DNAT rule
  for `131.153.158.178:909`, but accServer also occasionally targets
  `144.76.81.131:909`. Enumerate the pool or use a coarser match.
- Netholder restart loses iptables rule (netns recreated). Re-run the
  init container on netholder restart.
- `/api/audit` query param `user` parses as int64; frontend sends
  username string. Either: backend accepts string + JOIN, or frontend
  resolves username → id first.
- TOTP secret stored plaintext in DB column (matches Authy / GAuth
  prior art; documented trade-off in `totp.hpp`).
- React SPA bundle 588KB → 177KB gzipped; code-split into route
  chunks via dynamic `import()` to drop initial load.
- Drogon async logger silence in containers; investigate
  `setLogPath` + log shipping pattern.

## When working in this codebase

- **Architecture decisions live in `docs/architecture.md`** — read it
  before proposing structural changes.
- **The accweb audits in `docs/audit-*.md`** explain what we lifted
  (config struct shapes, log parser regexes, encoding helpers, REST
  endpoint contract, UX patterns) and what we deliberately did NOT
  reuse (process-spawning model, default passwords, plain `==` compare,
  no rate-limit, JWT-in-URL).
- **Per-subdir READMEs** (`controller/`, `web/`, `acc-server-wine/`,
  `docker/`) document local build commands and component-specific
  context.
- **Tests are first-class.** A change without a test fails review.
- **No business logic in `main.cpp`** or in any `register*Routes`
  function — those wire things together; service classes do the work.
- **`scripts/smoke-test.sh`** is the canonical "does the whole thing
  work" check. Run it after non-trivial changes.
