# controller

C++20 backend service for ACCServerLinux. Built on the
[Drogon](https://github.com/drogonframework/drogon) HTTP framework. Serves
the SPA, the REST + WebSocket API, holds SQLite state, and manages ACC
dedicated-server containers via the Docker Engine API (mediated by a
Tecnativa socket-proxy — see [`../docs/architecture.md`](../docs/architecture.md)).

233 ctest cases currently green; full feature set in production use.

## Requirements

- C++20 compiler (GCC 11+ / Clang 14+)
- CMake 3.20+
- Ninja (recommended) or Make
- Drogon runtime dependencies — system packages on Debian 12:
  - `libssl-dev libjsoncpp-dev libsqlite3-dev zlib1g-dev uuid-dev libc-ares-dev libbrotli-dev`
  - `liboath-dev` (TOTP) and `libbcrypt-dev` if available; otherwise vendored
- Optional: `ccache` (auto-detected)

Drogon itself is fetched via `FetchContent` at configure time (pinned to
`v1.9.13`). To use a system Drogon instead, install it and the build will
`find_package(Drogon CONFIG)` first. Force the vendored build with
`-DCONTROLLER_FORCE_FETCH_DROGON=ON`.

## Build

```sh
cmake -S . -B build -G Ninja
cmake --build build
```

The binary lands at `build/controller`. First configure is slow (Drogon
+ deps must compile); subsequent builds with `ccache` are quick.

### Build options

| Option | Default | Effect |
|---|---|---|
| `CONTROLLER_BUILD_TESTS` | `ON` | Build `controller_tests` (GoogleTest) |
| `CONTROLLER_FORCE_FETCH_DROGON` | `OFF` | Skip `find_package(Drogon)` and always vendor |

## Run

```sh
./build/controller
```

Listens on `0.0.0.0:8080` by default; configurable via
`CONTROLLER_LISTEN`. Probe:

```sh
curl http://localhost:8080/health
# {"status":"ok","version":"0.0.1"}
```

The compiled binary needs the matching SPA bundle under
`CONTROLLER_STATIC_ROOT` (default `/var/lib/controller/static/`) and a
reachable socket-proxy at `CONTROLLER_DOCKER_API_URL` to actually do
anything. Unknown routes fall back to `index.html` for client-side SPA
routing.

Graceful shutdown: send `SIGTERM` or `SIGINT` (Ctrl-C).

## Test

```sh
cmake --build build --target controller_tests
ctest --test-dir build --output-on-failure
```

Inventory (per [`../CLAUDE.md`](../CLAUDE.md#test-inventory)): 233 tests
across smoke, instance config, log parser, Docker API client, DB +
migrations, auth (incl. TOTP), lazytainer (sidecar), instance CRUD,
audit, WS log streaming, and password merge.

## Docker

The production image is built from the repo-root
[`docker/compose.yml`](../docker/compose.yml) via
[`Dockerfile`](Dockerfile). Manual build from this dir:

```sh
docker build -f Dockerfile -t accservercontroller:dev ..
docker run --rm -p 8080:8080 accservercontroller:dev
```

Multi-stage:
- **Stage 1 (`debian:12`)**: build tools + Drogon deps; compiles Drogon
  via FetchContent in Release mode; strips the binary; builds the
  React SPA and stages `web/dist`.
- **Stage 2 (`debian:12-slim`)**: runtime libs only; non-root user
  `controller:controller` (1000:1000); `EXPOSE 8080`. SPA bundle copied
  to `/var/lib/controller/static`.

## Source layout (`src/`)

Each feature is an **OBJECT library** in its own subdir, composed into
`controller_core` STATIC via the root `CMakeLists.txt`. Tests mirror
the layout under `tests/`. Full table in
[`../CLAUDE.md`](../CLAUDE.md#controller-code-map-controllersrc).

| Subdir | OBJECT lib | Owns |
|---|---|---|
| `api/instances/` | `controller_api_instances` | InstanceService + 10 REST handlers (CRUD + lifecycle) |
| `api/audit/` | `controller_api_audit` | `GET /api/audit` (admin) |
| `auth/` | `controller_auth` | bcrypt + sessions + RBAC + rate-limit + TOTP + login/logout/me/users endpoints |
| `db/` | `controller_db` | sqlite3 RAII wrapper, Migrator, repositories |
| `docker/` | `controller_docker` | Docker Engine API v1.43 client (drogon::Task coroutines) + DTOs + LogStreamParser |
| `instance/` | `controller_instance` | 7 ACC JSON config structs + (de)serializers + atomic write |
| `lazytainer/` | `controller_lazytainer` | SidecarManager — spawns the **wake-proxy** sidecar per instance (directory name is historical; the sidecar image is `acc-wake-proxy`, not lazytainer, since the de-host-net redesign) |
| `log/` | `controller_log` | 20 std::regex matchers ported from accweb |
| `ws/` | `controller_ws` | InstanceEventBus + BusRegistry + LogTailer + WS controller |
| `api/health.{hpp,cpp}` | linked directly | `/health` |
| `wiring/` | linked directly | bootstrap helpers |
| `config.{hpp,cpp}` | linked directly | env → ControllerConfig |
| `main.cpp` | `controller` binary | wires modules; no business logic |

## Project conventions

- **Route registration**: `app().registerHandler(path, fn, {Method})`
  from `main.cpp`, one `register<Module>Routes(HttpAppFramework&)` free
  function per module. No `HttpController` subclasses.
- **`acc::` is the project namespace.** Each feature gets a
  subnamespace (`acc::docker`, `acc::auth`, …).
- **Coroutines for all I/O**: `drogon::Task<T>` propagated through the
  call graph.
- **Repository pattern** for DB access — concrete repos in
  `db/repositories/`, take `Connection&` first, prepared statements
  only, `std::optional` for not-found, exceptions for genuine errors.
- **Test seam via interfaces** (e.g. `IDockerClient`, `ISidecarManager`,
  `LogStreamer`) — production wraps concrete classes in adapters; tests
  pass fakes.
- **Strict warnings**: `-Wall -Wextra -Wpedantic -Wshadow -Wconversion
  -Wsign-conversion -Wnull-dereference -Wdouble-promotion -Wformat=2`.
  Drogon headers marked SYSTEM to suppress its own noise.
- **JSON via jsoncpp** (Drogon's bundled choice). Free `toJson` /
  `fromJson` per struct.
- **One HTTP error pattern**: `acc::auth::makeJsonError(code, message)`
  returns `{"error": "..."}`.

## Configuration (env vars)

Full set in [`../docker/.env.example`](../docker/.env.example). The
controller's parser is [`config.cpp`](src/config.cpp); any non-empty
env value wins over defaults.
