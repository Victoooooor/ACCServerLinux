# docker/ — control-plane orchestration

This directory contains the `docker compose` stack for the **always-on
infrastructure** of ACCServerLinux: the C++ controller, the Tecnativa
docker-socket-proxy that mediates Docker API access, and the named volumes
that hold persistent state.

It does **not** manage individual ACC server instances. The controller spawns
those (and their UDP wake-proxy sidecars) dynamically through the Docker
Engine API. See [`../docs/architecture.md`](../docs/architecture.md)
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
| udp-wake-proxy sidecars | **no**        | spawned per-instance by the controller on acc-instances bridge |

---

## Security notes

* **Game containers are network-isolated (C1 closed).** ACC instance
  containers run on the `acc-instances` bridge, not host-net. They cannot
  reach the socket-proxy. The UDP wake-proxy sidecar owns the host-port
  publish and NATs traffic to the instance — no Docker access, no host-net,
  no NET_RAW capability.
* **Socket-proxy verbs are locked down.** The controller never sees the raw
  `docker.sock`. Only the verbs needed for the documented instance lifecycle
  are allowed (containers/images/networks/volumes/pause). `EXEC`, `BUILD`,
  `COMMIT`, `SWARM`, etc. are denied.
* **ACC binary is read-only.** The controller mounts `/srv/acc/binary` RO and
  passes the same RO mount down to each instance container. Game updates
  happen by rsyncing on the host, never by a running container writing to the
  binary.
* **Internal-only socket-proxy.** `controller-net` is a user-defined bridge.
  The socket-proxy publishes **no host port**; only the controller can reach
  it by service-name DNS (`docker-socket-proxy:2375`).
* **`acc-instances` bridge.** The controller also joins `acc-instances` so
  wake-proxy sidecars can POST their wake/pause callbacks back to
  `http://acc-controller:8080` by Docker DNS — no loopback or host publish
  needed.
* **`no-new-privileges`** is set on both services. Both services drop all Linux
  capabilities (`cap_drop: ALL`); neither needs any cap (controller listens on
  port 8080 > 1024; proxy communicates over a unix socket and listens on 2375).
  The socket-proxy is **not** `read_only`: its entrypoint regenerates
  `haproxy.cfg` from a template in `/usr/local/etc/haproxy`, so a read-only
  rootfs — or a tmpfs over that dir, which masks the template — makes it
  crash-loop. Its only writable surface is its own `haproxy.cfg`.
* **Disk exhaustion guard (M1).** The controller sets
  `HostConfig.LogConfig { "Type": "json-file", "Config": { "max-size": "10m",
  "max-file": "3" } }` on every spawned container (ACC instance and
  wake-proxy sidecar), bounding their stdout/stderr log growth to ~30 MiB per container.
  Tune via `CONTROLLER_LOG_MAX_SIZE` and `CONTROLLER_LOG_MAX_FILES` env vars.
  **Additionally**, `$ACC_CFG_HOST_PATH` (env `CONTROLLER_ACC_CFG_ROOT`)
  should be on a **quota’d or size-limited filesystem**: `accServer.exe` writes
  its own logs and race-result JSON files directly into the per-instance bind
  mount, unbounded, and the controller cannot cap that through the Docker API.
  A dedicated `ext4` volume with a size limit (or a per-user filesystem quota)
  is the complementary safeguard.  See `docs/audit-security-selfhosted.md §M1`.
* **Per-instance callback tokens** are 256-bit random values (RAND_bytes).
  Each lives in the wake-proxy sidecar's env and in the
  `instances.internal_token` SQLite column — both in plaintext. Anyone who
  can reach the socket-proxy and issue a container-inspect call can read it.
  The game container can no longer reach the proxy (C1 closed by bridge
  isolation); only the controller (bridge network) and the wake-proxy sidecar
  can reach it, and both hold the token legitimately. To rotate a token,
  delete and recreate the instance.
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

### Multi-tenant hardening — inter-container traffic on `acc-instances`

By default the `acc-instances` Docker bridge allows traffic between all
containers attached to it (Docker's `enable_icc=true` default). The controller,
every game container, every wake-proxy sidecar, and every netholder share this
bridge — they can ARP-scan, port-scan, and connect to each other freely.

For a single-tenant deployment (one operator's leagues + drivers) this is fine:
the only containers on the bridge are ones the operator's own controller
spawned. **For a multi-tenant deployment** (different leagues, friend's
servers, or a hosting service), an attacker who compromises one ACC instance
can reach peer instances' wake-proxy listeners or game ports directly. The
2026-05-23 security review flagged this in findings **N1**/**N2** (Kunos
relay + control-http bind on `0.0.0.0` within the shared bridge).

Two layers of mitigation are already in place:

* The Kunos relay accept loop **rejects** TCP from any source other than its
  paired netholder's bridge IP (peer-allowlist check in `udp-wake-proxy/
  kunos.go::peerAllowed`). DNS-resolved per accept, fails closed on resolver
  errors.
* The control-http endpoint is **token-gated** with a distinct per-instance
  `control_token` (migration 0003) — knowing the sidecar→controller token
  does not enable replay against the reverse direction.

If you need stronger defense, restrict inter-container traffic with one of:

1. **Disable ICC on a per-instance bridge.** Give each instance its own
   bridge (`acc-instance-<uuid>`) with `enable_icc=false`, joined only by
   that instance's netholder + wake-proxy + game container. The controller
   still joins a separate `controller-net` bridge to talk to socket-proxy
   and reach each instance's wake-proxy via a dedicated alias. This requires
   non-trivial changes to the controller's container-spec builder; not
   shipped today, documented for operators who want to add it.
2. **Add a firewall rule on the bridge interface.** `iptables -I DOCKER-USER
   -i br-<acc-instances-id> -o br-<acc-instances-id> -j DROP` blocks all
   inter-container traffic on that bridge, then explicitly ACCEPT the
   controller's flows. Less granular but works without code changes.

Neither option is required for the typical self-hosted deployment.

### Reverse-proxy requirement (mandatory for any non-local access)

The controller is bound to **loopback only** (`127.0.0.1:<port>`). This is
intentional and must not be changed. For any access beyond the local machine
you MUST put a TLS-terminating reverse proxy in front:

```
Browser  ──HTTPS──►  Caddy / nginx / Tailscale  ──HTTP──►  127.0.0.1:8080
```

**Why this is non-negotiable:**

* Session cookies carry `Secure; SameSite=Strict`. Browsers silently drop
  `Secure` cookies over plain HTTP — login will not work without TLS.
* The admin API (user management, instance lifecycle, audit log) must never
  travel over plaintext on an untrusted network.

**Quick setup examples:**

Caddy (recommended — auto-HTTPS via Let’s Encrypt):
```
# /etc/caddy/Caddyfile
acc.example.com {
    reverse_proxy 127.0.0.1:8080
}
```

nginx:
```nginx
server {
    listen 443 ssl;
    server_name acc.example.com;
    ssl_certificate     /path/to/cert.pem;
    ssl_certificate_key /path/to/key.pem;
    location / {
        proxy_pass http://127.0.0.1:8080;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
    }
}
```

Tailscale Funnel (zero-cert option for private access):
```bash
tailscale funnel --bg 8080
```

After the proxy is in place, ensure your `.env` has:
```
CONTROLLER_PUBLIC_BASE_URL=https://acc.example.com
CONTROLLER_SECURE_COOKIE=true
```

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
