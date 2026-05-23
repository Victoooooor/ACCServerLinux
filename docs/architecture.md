# Architecture — Custom ACC Controller

Status: draft v0. Open decisions marked **TBD**.

## Goal

Replace child-process model of accweb with controller-container + per-instance Docker containers, so each ACC server instance can be paused/woken independently. Modern C++ backend, modern SPA frontend, secure by default.

## High-level topology

```
                        Host (Linux)
┌──────────────────────────────────────────────────────────────────┐
│                                                                  │
│   ┌─────────────┐         ┌───────────────────────────────┐      │
│   │  Browser    │         │  controller container         │      │
│   │  (SPA)      │ ◄─HTTPS─►  C++ HTTP/WS server (Drogon)  │      │
│   └─────────────┘         │  SQLite state                 │      │
│                           │  ┌─────────────────────────┐  │      │
│                           │  │ Docker Engine API       │──┼──┐   │
│                           │  │ client (Unix socket)    │  │  │   │
│                           │  └─────────────────────────┘  │  │   │
│                           │  Idle watchdog + wake-proxy    │  │   │
│                           └───────────────────────────────┘  │   │
│                                                              │   │
│   docker.sock (mounted via socket-proxy, restricted verbs) ◄─┘   │
│                           │                                      │
│                           ▼                                      │
│   ┌──────────────────┐  ┌──────────────────┐                     │
│   │ acc-instance-1   │  │ acc-instance-2   │   ... acc-instance-N│
│   │ (Wine+accServer) │  │ (Wine+accServer) │                     │
│   │ ports 9231/9232  │  │ ports 9233/9234  │                     │
│   │ paused/running   │  │ paused/running   │                     │
│   └──────────────────┘  └──────────────────┘                     │
│                                                                  │
│   eth0 ── public ports for game traffic                          │
└──────────────────────────────────────────────────────────────────┘
```

## Container roles

### controller (single, always-on)
- C++ web service (REST + WebSocket/SSE)
- Holds SQLite DB with instance metadata + user accounts + audit log
- Talks to Docker Engine API (via Tecnativa socket-proxy) to manage instance containers
- Runs idle-watchdog workers that pause/wake instances based on player count + traffic
- Serves SPA static bundle
- Authenticates users, enforces RBAC

### acc-instance-N (0..many, ephemeral)
- One container per ACC server config
- Base image: `acc-server-wine` (Wine + xvfb-run + accServer.exe shim)
- ACC binary mounted RO from a shared volume
- Per-instance cfg/ mounted RW from named volume
- Port mapping: `9231+2N`/udp and `9232+2N`/tcp (or random + reverse lookup)
- Pause-able via `docker pause` without losing socket bindings
- Lifetime managed entirely by controller

### docker-socket-proxy (third container)
- Tecnativa/docker-socket-proxy
- Restricts Docker API verbs visible to controller:
  - Containers: list, inspect, create, start, stop, pause, unpause, remove, logs
  - Images: list, pull, inspect
  - Networks: read-only
  - Volumes: list, inspect, create, remove (controlled)
  - **Denies**: exec, build, host bind-mount mutation, network mutation
- Controller talks to `tcp://docker-socket-proxy:2375` not the raw socket
- Compromise of controller ≠ host root

## Stack — proposed

### Backend: **Drogon** (C++17/20)
- Async coroutines, mature, prod-tested
- HTTP/2, WebSocket, ORM (incl. SQLite driver), template engine
- Active maintenance (~11k stars, frequent releases)
- Single dep, fewer bolt-ons than uWebSockets
- Compares (see "Backend framework rationale" below)

### Frontend: **React 18 + Vite**
- Compiles to static SPA bundle, served by Drogon as static assets
- WS client for live log + instance state (native WebSocket API or socket.io-client)
- Form-heavy (ACC config editors) — react-hook-form + zod for validation
- State: Zustand (simple) or TanStack Query for server-state
- Styling: Tailwind CSS
- Routing: react-router v6
- Bundle ~80-120KB gzipped

### State: **SQLite** via Drogon ORM
- Embedded, single file, atomic writes
- WAL mode for concurrent readers
- Migrations via SQL files + version table
- One DB for controller (users, sessions, instances, audit); per-instance ACC config = JSON files on volume (matches accServer expectation)

### Auth: real user model from day 1
- bcrypt password hashes (cost 12)
- Sessions in SQLite with HttpOnly+Secure+SameSite=Strict cookies
- Rate limit on login (per-IP token bucket)
- TOTP 2FA optional per user
- RBAC: admin / mod / viewer roles
- Audit log: all state-changing actions logged with user+IP+timestamp

## Backend framework rationale

| Framework | Async | WS | ORM | Bound | Notes |
|---|---|---|---|---|---|
| **Drogon** | ✅ coroutines | ✅ | ✅ | full-stack | recommended |
| uWebSockets | ✅ | ✅ | ❌ | transport only | need bolt-ons for everything |
| Crow | ✅ (asio) | ✅ | ❌ | minimal | simpler than Drogon, less batteries |
| Pistache | ✅ | ❌ | ❌ | REST | no WS = need separate stack |
| oat++ | ✅ | ✅ | ✅ | full-stack | clean, less mature than Drogon |
| cpp-httplib | ❌ sync | ❌ | ❌ | trivial | too simple |
| Beast (Boost) | ✅ | ✅ | ❌ | low-level | high effort, Boost dep |

**Pick Drogon** unless we want to assemble pieces ourselves. uWebSockets is faster but the perf headroom is irrelevant here — we'll serve maybe 100 RPS peak.

## Frontend framework rationale — **React 18 + Vite (decided)**

For ACC controller UI needs:
- Reactive multi-instance dashboard with live state updates
- Form-heavy ACC config editors (7 JSON files, ~50 fields each)
- Live log streaming view (WS)
- Live race monitor (driver list, lap times, gaps)
- File upload (config import)
- Mobile responsive
- Role-based UI hiding

Chosen: **React 18 + Vite**. Largest ecosystem of forms libraries (react-hook-form + zod), mature WS hooks, well-known patterns for admin dashboards. Bundle larger than Svelte but irrelevant for an admin UI behind auth.

Library picks:
- **react-hook-form + zod** — form state + schema validation. Zod schemas can be generated from accweb's `config.go` ACC structs.
- **TanStack Query** — server state cache for REST endpoints (auto-revalidate, optimistic updates)
- **Zustand** — small global client state (auth user, sidebar collapsed, etc.)
- **react-router v6** — routing
- **Tailwind CSS** — utility-first; matches admin-UI aesthetic
- **shadcn/ui** — composable copy-paste components (button, modal, table, form), Radix primitives under the hood
- **Native WebSocket API** — no socket.io needed; one WS connection per active instance view

## Docker Engine API access pattern

```
controller ──HTTP──► docker-socket-proxy:2375 ──unix──► /var/run/docker.sock
```

Drogon makes HTTP calls via `drogon::HttpClient` to socket-proxy endpoint. JSON request bodies, JSON responses. No native Docker C++ SDK exists; raw API is well-documented and stable since v1.40.

Endpoints used:
- `POST /v1.43/containers/create` — spawn instance
- `POST /v1.43/containers/{id}/start`
- `POST /v1.43/containers/{id}/pause`
- `POST /v1.43/containers/{id}/unpause`
- `POST /v1.43/containers/{id}/stop`
- `DELETE /v1.43/containers/{id}` — remove
- `GET /v1.43/containers/{id}/json` — inspect (state, health)
- `GET /v1.43/containers/{id}/logs?follow=1` — stream stdout for live console

## Instance lifecycle

```
Create:
  POST /api/instances
    body: { name, track, configs: {...} }
    1. controller writes JSON files to volume `acc-cfg-<uuid>/`
    2. allocates port pair (9231+2N, 9232+2N)
    3. docker-create with image=acc-server-wine, env, ports, volumes
    4. row in SQLite: id, name, ports, container_id, status=created
    response: { id, ports, status }

Start:
  POST /api/instances/{id}/start
    1. docker-start container
    2. tail logs (start log-streaming goroutine)
    3. parse first lines for "server registered with backend"
    4. status=running

Pause (manual or auto-idle):
  POST /api/instances/{id}/pause
    1. docker-pause container
    2. status=paused

Wake (manual or on packet):
  POST /api/instances/{id}/wake
    1. docker-unpause container
    2. status=running

Stop:
  POST /api/instances/{id}/stop
    1. SIGTERM container, grace 30s, SIGKILL
    2. status=stopped

Delete:
  DELETE /api/instances/{id}
    1. ensure stopped
    2. docker rm container
    3. delete volume `acc-cfg-<uuid>/` (with confirmation)
    4. delete SQLite row
```

## Idle detection + auto-pause

Two signals fused:

1. **Player count** — controller polls each running instance's log file (mounted to controller too, or via docker logs API) every 30s, parses last "connected drivers: N" line. Zero for >threshold minutes → eligible.

2. **Packet traffic** — controller queries `docker stats` (rx/tx bytes delta) per instance container. Below threshold for >timeout → eligible.

When both signals say "idle for >30 min", auto-pause container.

Wake triggers:
- HTTP API call (manual or scheduled pre-warm)
- Inbound UDP packet on instance's port → handled by the **per-instance UDP wake-proxy sidecar (`acc-wake-proxy`)**; the original lazytainer-based design has been superseded (`docs/design-instance-bridge-wake-proxy.md`).

### UDP wake-proxy sidecar integration

For each ACC instance container, the controller also spawns a paired
`acc-wake-proxy` sidecar. Env configuration passed at spawn:

- `PROXY_UPSTREAM_HOST=acc-instance-<uuid>` — Docker-DNS name of the instance.
- `PROXY_LISTEN_UDP` / `PROXY_LISTEN_TCP` — port to publish on the host.
- `PROXY_UPSTREAM_UDP` / `PROXY_UPSTREAM_TCP` — matching port inside the instance.
- `LAZYTAINER_WAKE_CALLBACK_URL` / `LAZYTAINER_PAUSE_CALLBACK_URL` —
  `http://acc-controller:8080/api/internal/instances/<uuid>/wake|pause`
- `LAZYTAINER_CALLBACK_TOKEN` — per-instance 256-bit secret (DB column
  `instances.internal_token`). The handler verifies it with a constant-time
  compare; no loopback requirement for token-bearing rows.
- `PROXY_IDLE_TIMEOUT` — seconds before the proxy fires the pause callback.

The sidecar owns the host-port publish; the instance container exposes its
ports only on the `acc-instances` bridge (no `portBindings` on the instance
spec). On instance delete the controller stops and removes both containers.

## Port allocation strategy

- Each instance gets `(udp_port, tcp_port)` pair
- Default: `9231 + 2*idx` and `9232 + 2*idx` where idx = monotonic counter
- DB-tracked, never reused until instance deleted
- Range cap configurable; allocator detects collision and bumps

## Volume layout

```
host:/srv/acc/binary/                  # ACC server files (rsync'd from gaming box)
  accServer.exe
  *.dll
  ... other files

named volumes (managed by Docker, mounted at named paths):
  acc-cfg-<uuid>/                      # per-instance config + state
    cfg/
      settings.json
      configuration.json
      event.json
      eventRules.json
      entrylist.json
      assistRules.json
      bop.json
    log/                               # accServer writes here
    results/                           # session results JSON
```

Instance container mounts:
- `/srv/acc/binary` → `/opt/server/binary` (read-only)
- `acc-cfg-<uuid>` → `/opt/server/cfg` (read-write)
- Wine prefix → named volume `acc-wine-<uuid>` (per instance, persists)

Controller container mounts:
- SQLite DB → named volume `controller-db`
- Read-only mount of all `acc-cfg-*` for log parsing (optional; could use docker logs API)

## Network model — bridged + wake-proxy (decided; supersedes host-net)

Instances run on the **`acc-instances` bridge network** with published game
ports. Each instance is paired with a **UDP wake-proxy sidecar** that:

- Owns the published host port (UDP + TCP).
- NATs UDP per-client flow to the instance by Docker-DNS name.
- Fires the controller's token-gated `/api/internal/instances/{id}/wake`
  callback on inbound-while-idle (debounced).
- Reports `last-activity`; controller idle logic pauses after the
  configured timeout.

This arrangement closes finding **C1** at the root: ACC instance containers
are network-isolated on a bridge and cannot reach the socket-proxy at all.
No host firewall rule is required.

**`userland-proxy: false`** in `/etc/docker/daemon.json` (see
`docker/daemon.json.example`) keeps published-port latency at kernel-DNAT
speed — measured equivalent to the old host-net path (see
`docs/design-instance-bridge-wake-proxy.md §3`).

The controller joins both `controller-net` (for socket-proxy access) and
`acc-instances` (so wake-proxy sidecars can POST their callbacks to
`http://acc-controller:8080` by Docker DNS without needing host-net).

Port collisions are still managed by the controller's DB-backed allocator.

## Live streaming model

For each running instance, controller maintains:
- One goroutine equivalent (C++ async task) per instance that calls `GET /containers/{id}/logs?follow=1`
- Parses lines via regex matchers (lift from accweb's `logparser.go`)
- Emits structured events (player_join, lap_completed, weather_change, error)
- Broadcasts via WebSocket to subscribed UI clients per instance
- Persists events to SQLite for replay

UI clients subscribe to `/ws/instance/{id}` after auth. Server pushes JSON-encoded events.

## Auth + RBAC model

Users table:
```sql
CREATE TABLE users (
  id INTEGER PRIMARY KEY,
  username TEXT UNIQUE NOT NULL,
  password_hash TEXT NOT NULL,    -- bcrypt cost 12
  role TEXT NOT NULL CHECK(role IN ('admin','mod','viewer')),
  totp_secret TEXT,                -- nullable
  created_at INTEGER,
  last_login INTEGER
);

CREATE TABLE sessions (
  id TEXT PRIMARY KEY,             -- 128-bit random
  user_id INTEGER NOT NULL,
  created_at INTEGER NOT NULL,
  expires_at INTEGER NOT NULL,
  user_agent TEXT,
  ip TEXT
);

CREATE TABLE audit_log (
  id INTEGER PRIMARY KEY,
  user_id INTEGER,
  action TEXT NOT NULL,            -- "instance.start", "user.create", etc
  resource TEXT,                   -- "instance:abc", "user:bob"
  ip TEXT,
  ts INTEGER NOT NULL,
  details TEXT                     -- JSON blob
);

CREATE TABLE login_attempts (
  ip TEXT NOT NULL,
  ts INTEGER NOT NULL,
  success INTEGER NOT NULL,
  INDEX(ip, ts)
);
```

Login flow:
1. `POST /api/login {username, password}`
2. Rate-limit by IP (5 failures / 5 min)
3. bcrypt verify; on success, optionally prompt TOTP
4. Issue session cookie (HttpOnly, Secure, SameSite=Strict)
5. Audit log entry

RBAC enforcement: middleware on every state-changing endpoint reads session → user.role → check vs required role for endpoint.

## Build + deploy

- `controller/` C++ project, CMake-based, Drogon as fetchcontent or vendored
- `web/` SPA project (Vue or Svelte), built to static dist
- Multi-stage Dockerfile: build C++ → strip → alpine runtime; build SPA → static → COPY into controller image
- `acc-server-wine/` separate Dockerfile: alpine + wine + xvfb + entrypoint that runs accServer.exe
- Compose file orchestrates: controller, docker-socket-proxy, named volumes
- Instances spawned dynamically by controller (NOT in compose)

## Repo layout (next iteration)

```
ACCServerLinux/
├── controller/                  # C++ backend
│   ├── CMakeLists.txt
│   ├── src/
│   │   ├── main.cpp
│   │   ├── api/                 # REST handlers
│   │   ├── auth/                # session, RBAC
│   │   ├── docker/              # Docker API client
│   │   ├── instance/            # lifecycle
│   │   ├── log/                 # log parser (port of accweb's regexes)
│   │   ├── db/                  # SQLite migrations + repo
│   │   └── ws/                  # WebSocket handlers
│   ├── include/
│   ├── tests/                   # GoogleTest / Catch2
│   └── Dockerfile
├── web/                         # SPA frontend
│   ├── package.json
│   ├── vite.config.ts
│   ├── src/
│   │   ├── views/
│   │   ├── components/
│   │   ├── stores/
│   │   ├── api/
│   │   └── data/                # ports of cars.js, tracks.js
│   └── Dockerfile (or built and COPY'd into controller image)
├── acc-server-wine/             # per-instance container image
│   ├── Dockerfile
│   └── entrypoint.sh
├── docker/
│   └── compose.yml              # controller + socket-proxy + volumes
├── docs/
│   ├── audit-*.md
│   ├── architecture.md          # this file
│   └── ...
├── scripts/
│   └── install.sh               # host bootstrap
└── README.md
```

## Decisions locked

1. ✅ Frontend: **React 18 + Vite** (+ Tailwind, shadcn/ui, react-hook-form/zod, TanStack Query, Zustand, react-router v6)
2. ✅ Network model: **bridged + published ports** for ACC instances on the
   `acc-instances` bridge. Host-net was reversed (`docs/design-instance-bridge-wake-proxy.md`).
   `userland-proxy:false` keeps kernel-DNAT latency at par. Port collisions
   managed by controller allocator.
3. ✅ Wake-on-packet: **UDP wake-proxy sidecar per instance** (`acc-wake-proxy`);
   no Docker access, no host-net, no NET_RAW. Replaces the lazytainer fork.
4. ✅ SPA delivery: **bundled into controller image** at build time (multi-stage Dockerfile: build SPA, COPY dist into controller image, Drogon serves as static files). Separate nginx adds ops cost for no benefit at this scale.

## Constraints carried forward

- ACC server binary must be acquired off-box (Steam ownership) and rsync'd to host
- No Steam credentials live on server
- All inter-container HTTP uses internal network; nothing exposed beyond:
  - Controller HTTP/WS port (behind reverse proxy + TLS)
  - Per-instance game ports (UDP 9231+, TCP 9232+)
- Container runs as non-root with `cap_drop: ALL`, `no-new-privileges`
