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

| Sev | ID | Area | Issue | Status |
|-----|----|------|-------|--------|
| 🔴 Critical | C1 | Host | Untrusted host-net game container can reach the socket-proxy → `containers/create` → host root | **FIXED** — de-host-net (bridge isolation); host firewall approach from b1cf3c2 superseded |
| 🟠 High | H1 | Resource | acc-instance container has **no** memory / hard-CPU / pids limit (DTO lacks the fields) | fixed |
| 🟠 High | H2 | Resource | sidecar + socket-proxy have **no** limits; no max-instance cap → aggregate "nest" unbounded | fixed |
| 🟠 High | H3 | Exposure | Controller serves plaintext HTTP on `0.0.0.0:8080`; no enforced TLS for public exposure | fixed |
| 🟠 High | H4 | Host | lazytainer sidecar over-privileged: full caps + NET_ADMIN/NET_RAW, no `no-new-privileges`, root, host-net, Docker access | **SUPERSEDED** — wake-proxy has no Docker access, no host-net, no NET_RAW, capDrop ALL |
| 🟡 Medium | M1 | Resource | Instance logs/results + json-file container logs unbounded → host disk exhaustion | fixed |
| 🟡 Medium | M2 | Auth | Legacy NULL-token internal callback accepts any RFC1918 peer | fixed |
| 🟡 Medium | M3 | Host | socket-proxy + controller missing `cap_drop: ALL`; proxy not `read_only` (README falsely claims it is) | fixed |
| 🟡 Medium | M4 | Supply | acc-server-wine ships `wget`/`gnupg`/`cabextract` in runtime; images not digest-pinned; WineHQ key unverified | fixed |
| 🟡 Medium | M5 | Host | No `ReadonlyRootfs` on any container | fixed |
| ⚪ Low | L1 | Auth | Callback token in container env + DB plaintext (inspectable via proxy) | noted; bounded — socket-proxy no longer reachable from game container |
| ⚪ Low | L2 | Auth | Login rate-limit shares one bucket behind a reverse proxy (DDoS out of scope) | noted |
| ⚪ Low | L3 | Docs | README + Dockerfile comments drift from reality (security-relevant) | fixed |
| ⚪ Low | L4 | Ops | No HEALTHCHECK on acc-server-wine; WS instance-id charset unconstrained | open |

### Round 2 — 2026-05-23 review (N1–N6, P1–P9)

| Sev | ID | Area | Issue | Status |
|-----|----|------|-------|--------|
| 🟠 | N1 | Wake-proxy | Kunos relay listened on `0.0.0.0:9090` of the `acc-instances` bridge — any peer container could MITM the lobby session | **FIXED** — `KunosRelay.peerAllowed` (`udp-wake-proxy/kunos.go`) restricts accept to DNS-resolved `PROXY_UPSTREAM_HOST`; commit `ff4cd10` |
| 🟠 | N2 | Wake-proxy | Control-http on `0.0.0.0:9091`; only token-gating defended the surface | **PARTIAL** — control HTTP still binds the broader interface but now uses a SEPARATE per-instance `control_token` (N5 fix). ICC tightening documented in `docker/README.md` |
| 🟡 | N3 | Controller | `instanceId` interpolated into wake-proxy URL without revalidation | **FIXED** — `isValidInstanceIdForUrl` gate enforces RFC 4122 v4 shape at every URL site; commit `ca85808` |
| 🟡 | N4 | Supply | `CONTROLLER_NETHOLDER_IMAGE` + `CONTROLLER_IPTABLES_INIT_IMAGE` default to tags, not digests; a typo or registry compromise yields a privileged image | **NOTED** — digest-pin recommendation added to `USAGE.md` + `acc-iptables-init/README.md`; controller does not enforce it |
| 🟡 | N5 | Auth | Single token used in BOTH controller↔sidecar directions (confused-deputy) | **FIXED** — migration 0003 adds `control_token`; sidecar reads `WAKE_PROXY_CONTROL_TOKEN` (falling back to legacy `LAZYTAINER_CALLBACK_TOKEN` for pre-0003 rows); commit `ca85808` |
| 🟡 | N6 | Exposure | `CONTROLLER_LISTEN` defaults `0.0.0.0:8080` inside container; bridge peers can reach login API | **NOTED** — compose still publishes only on loopback at host level; the in-container `0.0.0.0` is needed so wake-proxy callbacks reach `acc-controller:8080`. ICC mitigation documented as the structural fix |

Performance items P1, P2, P3, P4, P6, P7 implemented (commits `ff4cd10`,
`d9be3d7`, `ced2ae5`). P5 (background audit writer) and P8 (event-bus
shared_ptr fanout) reviewed and deferred — see commit `d9be3d7`'s body.

### Round 2 — wake-defeating regressions (live, 2026-05-23)

Surfaced during operator live testing of the keepalive deployment. All
fixed before close; logged here because each was independently capable
of defeating `docker pause`. Full byte-level detail in
`server-roundtrips.md §E.1`.

| ID | Trigger | Severity | Status |
|----|---------|----------|--------|
| W1 | Docker HEALTHCHECK + cgroup-v2 freezer unfreeze | 🟠 | **FIXED** — controller emits `Config.Healthcheck.Test=["NONE"]` on spawned containers (`b6c6f43`) |
| W2 | Bare TCP SYN waking from lobby hover / scanners | 🟠 | **FIXED** — `tcpproxy.go` requires ≥64-byte PSH within 3 s before firing OnInbound (`09106ec`) |
| W3 | LAN-client browser-ping variant (byte 4 = 0x01) | 🟠 | **FIXED** — classifier no longer pins byte 4 (`e354809`) |

### Round 3 — privileged-sidecar surface introduced for paused-RAM reclaim

New component: `acc-memreclaim` — short-lived sidecar that writes the
target container's `cgroup-v2 memory.reclaim` file after `docker pause`.
Opt-in via `CONTROLLER_MEMRECLAIM_ENABLED=true`. Default OFF.

Hardening summary (Tier-A from the 2026-05-23 prior-turn analysis):

| Surface | Hardening |
|---|---|
| Cap surface | `cap_drop ALL`, `cap_add DAC_OVERRIDE` only |
| Image | `FROM scratch` + 1 static Go binary (~2 MB), digest-pin recommended |
| Mount | single-file bind: `/sys/fs/cgroup/system.slice/docker-<full-id>.scope/memory.reclaim` → `/r:rw`. NOT `/sys/fs/cgroup` wholesale. |
| Network | `none` — no DNS, no listener, no peer reachability |
| Filesystem | `read_only=true` rootfs + `tmpfs:/tmp` 8 MiB |
| Resources | mem=16 M, cpu=0.1, pids=8 |
| Lifetime | autoRemove, ~10 ms typical |
| Escape primitives | none — no SYS_ADMIN, no mount(), no pivot_root, no setns, no /proc, no /dev |

Trust-boundary impact: comparable to `acc-iptables-init` (also one-shot
privileged). Strictly less privileged on the cap axis (DAC_OVERRIDE <
NET_ADMIN) but with `/sys` bind instead of netns join. Worst-case impact
under image compromise + Tier-A: write garbage to ONE container's
`memory.reclaim` file. Kernel parses + ignores invalid input; no
container-escape primitive in the cap or mount set.

Controller-side hardcoded validation:
- `targetContainerId` must be 64 lowercase-hex chars before being
  interpolated into the bind path (defence against future code paths
  feeding non-Docker-id strings).
- Spec asserted by unit tests: any regression that drops a cap, widens
  the mount, removes `network=none`, or relaxes the rootfs flag fails
  the test suite.

Operator note: image digest pin recommended for production same as N4.

---

## 🔴 C1 — Game container → Docker socket-proxy → host root

**STATUS: FIXED** — closed by the de-host-net re-architecture
(`docs/design-instance-bridge-wake-proxy.md`; merged in this branch).

**The original chain (historical):**

1. `acc-instance` ran `networkMode = "host"` — architecture-locked for UDP latency.
2. Host network ⇒ the container's `127.0.0.1` was the host's loopback.
3. The socket-proxy was published on `127.0.0.1:2375` so host-net lazytainer
   sidecars could reach it.
4. ⇒ A compromised game container could also reach `127.0.0.1:2375` and
   POST `/containers/create` with `Binds:["/:/host"], Privileged:true` → host root.

**Fix applied (closes at the root via Docker config, no host script):**

- ACC instance containers now run on the **`acc-instances` bridge network**
  with published game ports. They cannot reach the socket-proxy, which lives
  only on the internal `controller-net` bridge.
- The `127.0.0.1:2375` ports stanza has been **deleted** from `compose.yml`.
  The socket-proxy is now internal-only; only the controller can reach it by
  bridge DNS.
- The host iptables uid-rule from `b1cf3c2` (`scripts/harden-host.sh`) is
  **superseded and deleted**. Network isolation via Docker config is the fix,
  not a host firewall.
- The UDP wake-proxy sidecar (replaces lazytainer) needs **no Docker access**
  — it holds no Docker socket, no host-net, no `containers/create` capability.
  So even if the proxy sidecar were compromised, there is no Docker API path.

**Residual risk:** none for the game container reaching the socket-proxy.
`userns-remap` remains an optional additional layer for defense-in-depth but
is not required to close C1.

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

**STATUS: SUPERSEDED** — the lazytainer fork (`lazytainer-fork/`) has been
deleted and replaced by the **UDP wake-proxy sidecar** (`udp-wake-proxy/`).

The new sidecar has none of the H4 surface:
- **No Docker access** — no Docker socket mount, no `DOCKER_HOST` env,
  no `ContainerList`/`NegotiateAPIVersion` calls.
- **No host-net** — runs on the `acc-instances` bridge.
- **No NET_RAW / NET_ADMIN** — it is a pure UDP NAT relay + HTTP callback
  client; packet capture is not needed.
- **`capDrop: ALL`** + `no-new-privileges` + non-root (Dockerfile has
  `USER nonroot:nonroot` from the distroless base; `buildSpec` in
  `sidecar.cpp` overrides this to `user 65534:65534` — "nobody") +
  `read_only` rootfs.
- **Distroless static base** — no shell, no package manager, no wget.

The original H4 issue (second C1-path via the sidecar) no longer exists.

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
  `read_only: true` with a tmpfs. **Applied:** `cap_drop: [ALL]` +
  `no-new-privileges` on both services. The proxy is left writable: making it
  `read_only` with a tmpfs over `/usr/local/etc/haproxy` masks the in-image
  `haproxy.cfg.template` (a tmpfs starts empty) → crash-loop (caught in e2e).
  README corrected to state it is not read_only and why.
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
- C1 is fully closed by de-host-net (bridge isolation). The lazytainer fork
  and `lazytainer-fork/` directory have been deleted; the wake-proxy sidecar
  (`udp-wake-proxy/`) replaces it with no Docker access and no host-net.
