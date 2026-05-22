# docker/ — control-plane orchestration

This directory contains the `docker compose` stack for the **always-on
infrastructure** of ACCServerLinux: the C++ controller, the Tecnativa
docker-socket-proxy that mediates Docker API access, and the named volumes
that hold persistent state.

It does **not** manage individual ACC server instances. The controller spawns
those (and their lazytainer wake-on-packet sidecars) dynamically through the
Docker Engine API. See [`../docs/architecture.md`](../docs/architecture.md)
for the full topology.

---

## Quick start

```sh
cd docker
cp .env.example .env
$EDITOR .env                                    # set CONTROLLER_PUBLIC_BASE_URL, etc.

# Make sure the ACC server files exist on the host at $ACC_BINARY_HOST_PATH
# (typically /srv/acc/binary). Get them from a Steam-licensed Windows box:
#     rsync -av user@gaming-box:'C:/Program Files/.../server/' /srv/acc/binary/

docker compose up -d
docker compose logs -f controller
# Visit http://localhost:8080  (or your CONTROLLER_PUBLIC_BASE_URL)
```

A non-technical user only needs:

1. Copy `.env.example` → `.env`, fill in the admin password and the public URL.
2. Make sure `/srv/acc/binary/accServer.exe` exists on the host.
3. `docker compose up -d` and visit the URL.

---

## What this compose stack manages

| Component               | Managed here? | Notes                                                  |
|-------------------------|---------------|--------------------------------------------------------|
| `controller`            | yes           | built from `../controller/Dockerfile`                  |
| `docker-socket-proxy`   | yes           | pinned to `tecnativa/docker-socket-proxy:0.3.0`        |
| Named volumes           | yes           | `controller-db`, `acc-binary`, `acc-cfg-shared`        |
| Internal bridge network | yes           | `controller-net` (name: `acc-controller-net`)          |
| acc-server-wine containers | **no**     | spawned per-instance by the controller via Docker API  |
| lazytainer sidecars     | **no**        | spawned per-instance by the controller                 |

---

## Security notes

* **Socket-proxy verbs are locked down.** The controller never sees the raw
  `docker.sock`. Only the verbs needed for the documented instance lifecycle
  are allowed (containers/images/networks/volumes/pause). `EXEC`, `BUILD`,
  `COMMIT`, `SWARM`, etc. are denied. A controller compromise should not be
  able to escalate to host root through Docker.
* **ACC binary is read-only.** The controller mounts `/srv/acc/binary` RO and
  passes the same RO mount down to each instance container. Game updates
  happen by rsyncing on the host, never by a running container writing to the
  binary.
* **Internal network.** `controller-net` is a user-defined bridge. The
  socket-proxy publishes no host port; the controller reaches it only by
  service-name DNS (`docker-socket-proxy:2375`).
* **Reverse proxy in front for production.** Host port `8080` is published
  bare. For any non-localhost exposure, put Caddy / nginx / Tailscale Funnel
  in front for TLS termination and Host-header / IP allow-listing. The
  controller’s session cookies are `Secure; SameSite=Strict`, so they require
  HTTPS to work in browsers anyway.
* **`no-new-privileges`** is set on both services; the socket-proxy runs
  `read_only: true` with a `tmpfs` `/tmp`.
* **Login rate-limit behind a reverse proxy.** The per-IP login limiter keys
  on the TCP socket peer address (`peerAddr` — Drogon's `req->getPeerAddr()`),
  not on `X-Forwarded-For`. This is deliberate: trusting `X-Forwarded-For`
  would let any client spoof an arbitrary IP and bypass the limit. The
  trade-off is that when the controller sits behind a reverse proxy (Caddy,
  nginx, Tailscale Funnel, etc.), every login attempt arrives from the proxy's
  loopback or bridge IP, so all users share a single bucket. The default
  threshold is 5 failures in a 5-minute sliding window
  (`LoginRateLimiter::Config` in `controller/src/auth/rate_limit.hpp`).
  If you run a reverse proxy in front, consider raising the threshold to
  account for your expected concurrent user count, or terminate auth directly
  on the controller port and enforce IP-based limits at the proxy layer instead.

---

## Operations cookbook

### Update the ACC server binary

```sh
rsync -av user@gaming-box:'C:/.../server/' /srv/acc/binary/
docker compose restart controller        # optional; binary is read at spawn time
```

Running instances pick up the new binary the next time they're (re)started
or recreated.

### Update the controller code

```sh
git pull
docker compose build controller
docker compose up -d controller
```

This will recreate **only** the controller container. The socket-proxy and
all running ACC instance containers are untouched.

### Stop cleanly

```sh
docker compose down
```

This stops `controller` and `docker-socket-proxy`. It does **not** touch the
ACC instance containers — they were spawned outside this compose project. If
the controller has a shutdown hook implemented, it will issue graceful stops
to its instances before exiting; otherwise, stop them manually or just let
them keep running (they're independent containers).

### Wipe state — DESTRUCTIVE

```sh
docker compose down -v
```

This removes the `controller-db` volume (SQLite database — users, sessions,
instance metadata, audit log) and the `acc-cfg-shared` parent volume. The
`acc-binary` volume is a bind onto the host path, so the binary itself
survives. **Per-instance** `acc-cfg-<uuid>` volumes managed by the controller
are NOT removed by `down -v` because they aren't declared in this compose
file — clean them up via the controller UI before wiping, or with
`docker volume prune` afterwards.

---

## Bind-mount the ACC binary from a host path

By default the `acc-binary` volume is a `bind` driver pointing at
`$ACC_BINARY_HOST_PATH` (default `/srv/acc/binary`). If you prefer a fully
managed Docker volume and rsync into it via a one-shot helper container, or
you want a different bind layout, see
[`bind-mount-acc-binary.example.yml`](bind-mount-acc-binary.example.yml).

Apply with:

```sh
docker compose -f compose.yml -f bind-mount-acc-binary.example.yml up -d
```

---

## File reference

| File                                  | Purpose                                                   |
|---------------------------------------|-----------------------------------------------------------|
| `compose.yml`                         | Main stack definition                                     |
| `.env.example`                        | Template for `.env` (host paths, secrets, URLs)           |
| `bind-mount-acc-binary.example.yml`   | Overlay showing a different binary-mount strategy         |
| `README.md`                           | This file                                                 |
