# controller

C++20 backend service for ACCServerLinux. Built on the
[Drogon](https://github.com/drogonframework/drogon) HTTP framework. Manages
ACC dedicated-server containers via the Docker Engine API (see
[`../docs/architecture.md`](../docs/architecture.md)).

This directory currently holds the **scaffold only**: a hello-world binary
that listens on port 8080 and exposes `GET /health`. Business logic (Docker
client, auth, instance lifecycle, log streaming, WebSockets, DB) lands in
follow-up tasks.

## Requirements

- C++20 compiler (GCC 11+ / Clang 14+)
- CMake 3.20+
- Ninja (recommended) or Make
- Drogon runtime dependencies — system packages on Debian 12:
  - `libssl-dev libjsoncpp-dev libsqlite3-dev zlib1g-dev uuid-dev libc-ares-dev libbrotli-dev`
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

The binary lands at `build/controller`. First configure is slow (Drogon +
deps must compile); subsequent builds with `ccache` are quick.

### Build options

| Option | Default | Effect |
|---|---|---|
| `CONTROLLER_BUILD_TESTS` | `ON` | Build `controller_tests` (GoogleTest) |
| `CONTROLLER_FORCE_FETCH_DROGON` | `OFF` | Skip `find_package(Drogon)` and always vendor |

## Run

```sh
./build/controller
```

Listens on `0.0.0.0:8080`. Probe:

```sh
curl http://localhost:8080/health
# {"status":"ok","version":"0.0.1"}
```

Static SPA bundle is served from `/var/lib/controller/static/` (configured
in `src/main.cpp`). In dev that path won't exist — only `/health` will
respond. The production Docker image creates the directory and the SPA
build will be copied in by a later task. Unknown routes fall back to
`index.html` for client-side SPA routing.

Graceful shutdown: send `SIGTERM` or `SIGINT` (Ctrl-C). The process flushes
logs and exits 0.

## Test

```sh
cmake --build build --target controller_tests
ctest --test-dir build --output-on-failure
```

The current test suite is a smoke test — it proves the harness wires up
correctly. Real unit/integration tests follow as modules land.

## Docker

```sh
docker build -t accservercontroller:dev .
docker run --rm -p 8080:8080 accservercontroller:dev
```

Multi-stage build:
- **Stage 1 (`debian:12`)**: build tools + Drogon deps; compiles Drogon
  via FetchContent in Release mode; strips the binary.
- **Stage 2 (`debian:12-slim`)**: runtime libs only; non-root user
  `controller:controller` (1000:1000); `EXPOSE 8080`.

## Project conventions

- **Route registration style**: `app().registerHandler(path, fn, {Method})`
  from `main.cpp`, with one `register<Module>Routes(HttpAppFramework&)`
  free function per module. We do **not** use `HttpController` subclasses.
  This keeps routing centralized and grep-friendly.
- **Layout** mirrors `docs/architecture.md` §"Repo layout":

  ```
  controller/
    CMakeLists.txt
    Dockerfile
    src/
      main.cpp
      api/       — REST handlers   (health.* lives here)
      auth/      — sessions, RBAC   (TODO)
      docker/    — Docker API client (TODO)
      instance/  — lifecycle        (TODO)
      log/       — log parser       (TODO)
      db/        — SQLite layer     (TODO)
      ws/        — WebSocket        (TODO)
    tests/
      CMakeLists.txt
      smoke_test.cpp
  ```

- **C++20**, warnings-as-information (`-Wall -Wextra -Wpedantic -Wshadow`,
  no `-Werror` yet — flip on once the codebase is real).
- **Modern C++**: no naked `new`/`delete`, prefer `std::string_view` for
  non-owning string params, prefer free functions over singletons where
  Drogon doesn't force our hand.

## Planned modules (from `docs/architecture.md`)

- `auth/` — bcrypt + sessions + RBAC + TOTP
- `db/` — SQLite migrations + repos via Drogon ORM
- `docker/` — HTTP client talking to `docker-socket-proxy:2375`
- `instance/` — ACC server container lifecycle (create / start / pause /
  unpause / stop / delete) + port allocator + lazytainer sidecar
- `log/` — port of accweb's `logparser.go` regex matchers
- `ws/` — per-instance WebSocket fan-out for live log + events
- `api/` — REST handlers for instances, users, sessions, audit log
