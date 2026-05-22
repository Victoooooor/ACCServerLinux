# Security Review — ACC Controller stack (pre-public-exposure)

**Date:** 2026-05-22
**Reviewer:** static review (Claude, max-effort pass)
**Subject:** the self-hosted ACC controller stack in this repo (controller +
socket-proxy + dynamically-spawned acc-instance & lazytainer containers).
**Scope (as requested):** host containment across the whole Docker nest and
for individual containers; resource limits everywhere; common attacks.
**Out of scope (as requested):** DDoS / volumetric attacks.
**Method:** static read of `docker/compose.yml`, both Dockerfiles, the
lazytainer fork, and the C++ container-spawn + auth paths. **Nothing was built
or run** — findings are from code/config inspection. Live verification items
are called out where they matter (see C1).

---

## Verdict

**Not safe to expose to the public internet as-is.** The application/auth layer
is genuinely well-built. The **infrastructure** layer has one **Critical**
host-root path and several **High** resource/exposure gaps. The least-trusted
component in the system — the closed-source `accServer.exe` running under Wine
and parsing untrusted public UDP — currently has a direct path to host root.

Most fixes are Docker Compose config plus ~4 new fields on one C++ DTO; not a
rearchitecture.

## Threat model

- **Least-trusted component:** the `acc-instance` container. Closed-source
  Windows binary, Wine, **public UDP** attack surface. Assume it can be popped.
- **Crown jewel:** root on the host.
- **Intended trust boundary:** the Tecnativa socket-proxy verb allowlist
  ("Compromise of controller ≠ host root", `docs/architecture.md:68`).
- **The hole:** that boundary assumes only the *controller* can reach the
  proxy. It cannot hold, because host-network instance containers share the
  host loopback with the proxy. See **C1**.

---

## Findings summary

| Sev | ID | Area | Issue |
|-----|----|------|-------|
| 🔴 Critical | C1 | Host | Untrusted host-net game container can reach the socket-proxy → `containers/create` → host root |
| 🟠 High | H1 | Resource | acc-instance container has **no** memory / hard-CPU / pids limit (DTO lacks the fields) |
| 🟠 High | H2 | Resource | sidecar + socket-proxy have **no** limits; no max-instance cap → aggregate "nest" unbounded |
| 🟠 High | H3 | Exposure | Controller serves plaintext HTTP on `0.0.0.0:8080`; no enforced TLS for public exposure |
| 🟠 High | H4 | Host | lazytainer sidecar over-privileged: full caps + NET_ADMIN/NET_RAW, no `no-new-privileges`, root, host-net, Docker access |
| 🟡 Medium | M1 | Resource | Instance logs/results + json-file container logs unbounded → host disk exhaustion |
| 🟡 Medium | M2 | Auth | Legacy NULL-token internal callback accepts any RFC1918 peer |
| 🟡 Medium | M3 | Host | socket-proxy + controller missing `cap_drop: ALL`; proxy not `read_only` (README falsely claims it is) |
| 🟡 Medium | M4 | Supply | acc-server-wine ships `wget`/`gnupg`/`cabextract` in runtime; images not digest-pinned; WineHQ key unverified |
| 🟡 Medium | M5 | Host | No `ReadonlyRootfs` on any container |
| ⚪ Low | L1 | Auth | Callback token in container env + DB plaintext (inspectable via proxy) |
| ⚪ Low | L2 | Auth | Login rate-limit shares one bucket behind a reverse proxy (DDoS out of scope) |
| ⚪ Low | L3 | Docs | README + Dockerfile comments drift from reality (security-relevant) |
| ⚪ Low | L4 | Ops | No HEALTHCHECK on acc-server-wine; WS instance-id charset unconstrained |

---

## 🔴 C1 — Game container → Docker socket-proxy → host root

**The chain:**

1. `acc-instance` runs `networkMode = "host"` (`controller/src/api/instances/service.cpp:229`) — architecture-locked for UDP latency.
2. Host network ⇒ the container's `127.0.0.1` **is the host's loopback**.
3. The socket-proxy is published on `127.0.0.1:2375` (`docker/compose.yml:78`), intentionally, so host-net lazytainer sidecars can reach it (`docker/compose.yml:73-76`).
4. ⇒ A compromised game container can also reach `127.0.0.1:2375`.
5. The proxy allows `CONTAINERS=1` + `POST=1` (`docker/compose.yml:43-44`). The Tecnativa proxy filters by **API path/verb only — never the request body**. So `POST /containers/create` with an arbitrary `HostConfig` (`Binds: ["/:/host"]`, `Privileged: true`) is permitted, followed by `/start`.
6. ⇒ **root on the host.** `EXEC=0` is irrelevant — `Cmd` is set at create time; no exec needed.

This voids the `architecture.md:68` guarantee. The verb allowlist contains a
*compromised controller* somewhat, but does **not** contain a compromised
host-network instance, because `containers/create` itself is the host-root
primitive and it is on the allowlist.

**Why Critical here specifically:** the component with the largest, most-exposed,
least-auditable attack surface (Wine + closed-source binary + raw public UDP)
is the one with the path — and it is about to go on the public internet.

**Note on the lazytainer coupling:** the loopback publish exists *solely* for
the sidecars. The fork POSTs pause/wake to the controller callback and returns
early (`lazytainer-fork/src/group.go:131-138`, `158-166`), but it still opens a
Docker client at startup (`lazytainer-fork/src/lazytainer.go:80,82` —
`NegotiateAPIVersion` + `ContainerList`) and in its monitor loop
(`group.go:80,249`). So lazytainer **still needs** the socket for discovery; the
publish cannot simply be deleted without the fork change in fix #3.

**Fix (layered — do #1 and #2 before exposure):**

1. **Host firewall: deny the game uid from the proxy.** The game process is
   pinned at uid 1000 (image `USER acc`; `capDrop:ALL` removes `CAP_SETUID`;
   `no-new-privileges` blocks setuid binaries — it cannot change uid).
   lazytainer runs as root; the controller uses the bridge DNS name, not
   loopback. So:
   ```bash
   # On the host. Loopback packets are locally-generated, so -m owner works.
   iptables  -A OUTPUT -o lo -p tcp --dport 2375 -m owner --uid-owner 1000 -j REJECT
   ip6tables -A OUTPUT -o lo -p tcp --dport 2375 -m owner --uid-owner 1000 -j REJECT
   ```
   Game container blocked; lazytainer (uid 0) + controller (bridge) unaffected.
   Assumes no userns-remap renumbering uid 1000.
2. **Enable Docker `userns-remap`** on the host (`/etc/docker/daemon.json:
   {"userns-remap":"default"}`). Then even if #1 is bypassed, a created
   container's "root" maps to an unprivileged host uid, and
   `--privileged` + host-bind escalation is refused/neutered. Re-test instance
   spawn after enabling.
3. **Longer-term (closes it at the root):** make the lazytainer fork
   **Docker-free** — have the controller pass the target container ID/ports
   directly, drop `ContainerList` / `NegotiateAPIVersion` and the
   `getContainers()` calls, keep pure-pcap counting + the existing callback
   actuation. Then the `127.0.0.1:2375` publish can be deleted and the proxy
   lives only on the internal bridge, unreachable from any host-net container.

**Live verification recommended:** from inside a running acc-instance container,
confirm `curl http://127.0.0.1:2375/version` succeeds today (it should) and
fails after applying #1.

---

## 🟠 H1 / H2 — Resource containment: essentially absent across the nest

**What is set today:**

| Container | Memory | CPU (hard) | PIDs | Notes |
|---|---|---|---|---|
| acc-instance | ❌ none | ❌ none | ❌ none | `buildAccContainerSpec` sets neither `memoryBytes` nor `cpuShares` (`service.cpp:205-263`) |
| lazytainer sidecar | ❌ none | ❌ none | ❌ none | `SidecarManager::buildSpec` sets none |
| socket-proxy | ❌ none | ❌ none | ❌ none | no limits in `compose.yml` |
| controller | ✅ `512m` | ❌ none | ❌ none | `mem_limit: 512m` (legacy compose key; honored by Engine) |

**DTO reality (grounds the fix):** `ContainerCreateSpec` (`controller/src/docker/types.hpp:103-149`)
has `memoryBytes` and `cpuShares`, and they are serialized
(`controller/src/docker/client.cpp:176-177`), but they are **never set**. There
is **no** `PidsLimit`, **no** `NanoCpus`/`CpuQuota` (so no *hard* CPU cap —
`cpuShares` is only a relative weight), **no** `Ulimits`, **no** `LogConfig`.

**Impact:** one exploited or buggy instance can OOM the host, fork-bomb it (no
pids cap), or peg every core. Nothing caps the *aggregate*: N instances ×
unbounded each, with no max-instance count. The port allocator bounds ports,
not RAM/CPU/PIDs.

**Fix:**

1. Add `nanoCpus` (int64), `pidsLimit` (int64), optional `ulimits` to
   `ContainerCreateSpec` + `toJson` (the HostConfig block in `client.cpp`) —
   small, mirrors the existing `memoryBytes` handling.
2. Set them in `buildAccContainerSpec` (instance) and
   `SidecarManager::buildSpec` (sidecar) from new `ControllerConfig` knobs with
   safe defaults, e.g. instance `Memory=2g, NanoCpus=2.0, PidsLimit=512`;
   sidecar `Memory=64m, NanoCpus=0.1, PidsLimit=64`.
3. Compose — add to **both** controller and socket-proxy:
   ```yaml
   mem_limit: 256m        # proxy; controller already has 512m
   cpus: 0.5
   pids_limit: 128
   ```
4. Add a `CONTROLLER_MAX_INSTANCES` cap in `InstanceService::create`, so
   worst-case host load = `max_instances × per-instance-limit` — a number you
   can size against the host.
5. Re-check the controller's `512m`: it holds SQLite + per-instance WS ring
   buffers (1000 events each) + log tailers. Size against expected instance
   count.

---

## 🟠 H3 — Plaintext control plane on `0.0.0.0:8080`

`docker/compose.yml:164` publishes `${CONTROLLER_HTTP_PORT:-8080}:8080` on
**all interfaces**, plaintext HTTP. Nothing enforces the reverse proxy the docs
assume. On a public VM, `docker compose up` exposes the **admin API + login** in
cleartext to the internet — credentials and session cookies are sniffable, and
the `Secure` cookie flag *downgrades* to off when it detects plain HTTP
(`controller/src/config.cpp:182-185`).

**Fix:** bind loopback by default —
`127.0.0.1:${CONTROLLER_HTTP_PORT:-8080}:8080` — and require operators to put
TLS (Caddy/nginx/Tailscale) in front, terminating HTTPS and forwarding to
loopback. Document it as a hard prerequisite, not a suggestion. Keep
`CONTROLLER_SECURE_COOKIE=true` in production.

---

## 🟠 H4 — Over-privileged lazytainer sidecar

`SidecarManager::buildSpec`: `capAdd = {NET_ADMIN, NET_RAW}`
(`controller/src/lazytainer/sidecar.cpp:184`), **no `capDrop`**, **no
`securityOpt`/no-new-privileges**, no `User`, `networkMode=host`, and it talks
to the Docker proxy. So it keeps the full default capability set (`CHOWN`,
`DAC_OVERRIDE`, `SETUID`, `KILL`, …) **plus** the two network caps, as root, on
the host network, with Docker access — a second C1-style host-root path if the
sidecar is compromised. Its base image is `alpine:latest` (unpinned).

**Fix:** `capDrop: ALL` then re-add only `NET_RAW` (pcap needs it; `NET_ADMIN`
is likely unnecessary for read-only counting — test dropping it); add
`no-new-privileges:true`; run as a dedicated non-root uid distinct from the
game's 1000; pin the base image to a digest. If H1's "Docker-free lazytainer"
lands, it also loses the need for Docker access.

---

## 🟡 Medium

- **M1 — Disk exhaustion.** The per-instance cfg dir is bind-mounted **RW**
  (`service.cpp:239-244`); accServer writes logs/results there unbounded, and
  instance container stdout uses the daemon's default json-file driver with no
  `max-size`. Either fills the host disk. **Fix:** put `$ACC_CFG_HOST_PATH` on a
  quota'd filesystem; add `LogConfig {max-size, max-file}` to the create spec
  (new DTO field) or set it daemon-wide.
- **M2 — Legacy callback fallback too broad.** For pre-token
  (`internal_token = NULL`) instances, the internal pause/wake handler falls
  back to accepting **any** RFC1918 peer, not just loopback
  (`controller/src/api/instances/handlers.cpp` ~546-566). Any container on any
  host bridge can then pause/wake those instances unauthenticated. Token-bearing
  rows are fine (256-bit, constant-time compared). **Fix:** log a startup WARN
  if NULL-token rows exist; refuse the legacy branch after a deprecation window.
- **M3 — Missing container hardening + doc drift.** Neither socket-proxy nor
  controller sets `cap_drop: ALL` (both need zero caps). The proxy is not
  `read_only` — and `docker/README.md` **falsely states** it runs
  `read_only: true` with a tmpfs. **Fix:** add `cap_drop: [ALL]` to both; make
  the proxy `read_only: true` with `tmpfs: /usr/local/etc/haproxy` (or a
  writable overlay only there); correct the README.
- **M4 — Supply chain.** `wget`/`gnupg`/`cabextract` remain in the
  acc-server-wine runtime image (no multi-stage) = ready-made post-exploit
  tooling; base images (`debian:12*`, `node:20-alpine`) and lazytainer
  `alpine:latest` are not digest-pinned; the WineHQ apt key is fetched at build
  with **no fingerprint verification**. **Fix:** purge build tools in a final
  layer (or multi-stage); pin digests; verify the WineHQ key fingerprint before
  trusting it.
- **M5 — Writable rootfs everywhere.** No `ReadonlyRootfs`. **Fix:** set
  `read_only` + explicit `tmpfs`/named writable mounts (Wine prefix, /tmp) on
  instances; the controller can likely run read-only with a writable DB volume.

## ⚪ Low / Info

- **L1 — Callback token exposure.** The 256-bit token sits in the sidecar's env
  and in a plaintext DB column; `CONTAINERS=1` lets anything reaching the proxy
  `inspect` it. Tolerable once C1's firewall is in place; consider tightening.
  **Applied (documented):** a comment in `controller/src/lazytainer/sidecar.cpp`
  (at the `LAZYTAINER_CALLBACK_TOKEN` env push) records the trade-off: token is
  256-bit RAND_bytes; exposure is bounded by the C1 firewall rule that blocks
  game uid 1000 from loopback:2375; the only reachable callers (controller on
  the bridge, lazytainer as uid 0) already hold the token legitimately; rotation
  is instance-recreate. Long-term closure is the Docker-free lazytainer path (C1
  fix #3) which removes the loopback proxy publish entirely.
- **L2 — Rate-limit bucket sharing.** The login rate-limit keys on the socket
  peer (`controller/src/auth/.../endpoints.cpp` `peerIp` — correctly *not*
  trusting `X-Forwarded-For`), so all users behind a reverse proxy share one
  bucket. Anti-credential-stuffing only; DDoS is out of scope. Note for tuning.
- **L3 — Docs drift.** README `read_only` claim (see M3) plus the
  acc-server-wine Dockerfile comment claiming "the controller passes
  `--user 1000:1000`" — it does **not** (`buildAccContainerSpec` never sets
  `user`); non-root comes solely from the image `USER acc`. A future edit could
  silently make Wine run as root. Fix the comment and/or set
  `spec.user = "1000:1000"` explicitly.
- **L4 — Ops.** No HEALTHCHECK on acc-server-wine (the daemon cannot tell a
  crashed-inside-Wine container from a healthy one); WS `extractInstanceId` uses
  `[^/]+` versus the `[A-Za-z0-9._-]{1,64}` used everywhere else (no injection —
  parameterized query — just inconsistent).

---

## What is already solid — do not touch

Checked and correct:

- **Sessions:** 256-bit `RAND_bytes`, hex-encoded (`auth/session.cpp`).
- **Cookies:** `HttpOnly` + `SameSite=Strict` + `Secure` (env-gated) + `Path=/`
  (`auth/endpoints.cpp:132-143`).
- **RBAC:** every sensitive route guarded; full route→guard map verified, no
  gaps. `/api/internal/*` correctly token-gated instead of session-guarded.
- **Constant-time compares:** internal token (XOR-accumulate) and bcrypt
  (`memcmp` on equal-length); bcrypt cost 12; sentinel hash defeats
  username-enumeration timing.
- **No path traversal:** instance UUIDs are server-generated (`RAND_bytes`) +
  charset-validated; cfg path is built from the UUID only.
- **No SSRF:** `dockerApiUrl` / `controllerInternalUrl` are env-only, never
  request-influenced.
- **No SQLi:** prepared statements throughout.
- **Peer IP from the socket, not `X-Forwarded-For`** — not spoofable.
- The **game container itself** has `capDrop:ALL` + `no-new-privileges`
  (`service.cpp:259-260`) — the right call. C1 is about what it can *reach*, not
  its own capabilities.

---

## Recommended fix order before going public

1. **C1** — host firewall rule + userns-remap (host config, minutes; closes the
   host-root path).
2. **H3** — bind 8080 to loopback + stand up a TLS reverse proxy.
3. **H1/H2** — resource limits: ~4 DTO fields + config knobs + compose limits +
   max-instance cap.
4. **H4** — sidecar caps + non-root + pinned base.
5. **M1** disk/log caps; **M3** proxy/controller `cap_drop` + fix README.
6. M4 / M5 / L* as hardening passes.

---

## Notes for whoever implements these

- The C++ changes (H1/H2, M1) touch `controller/src/docker/types.hpp` (DTO),
  `controller/src/docker/client.cpp` (`toJson`), `controller/src/api/instances/service.cpp`
  (`buildAccContainerSpec`), `controller/src/lazytainer/sidecar.cpp`
  (`buildSpec`), and `controller/src/config.{hpp,cpp}` (new env knobs). Add unit
  tests in the mirrored `controller/tests/...` dirs — a serializer change
  without a test fails review per `CLAUDE.md`.
- C1 #1/#2 and H3 are host/compose config and need no code change.
- C1 #3 (Docker-free lazytainer) is a Go change in `lazytainer-fork/` + dropping
  the env wiring in `sidecar.cpp` + the compose loopback publish.
