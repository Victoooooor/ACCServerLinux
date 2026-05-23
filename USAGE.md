# USAGE — quick build & deploy

Shortest path from a fresh Linux host to a running ACC dedicated server
with a web UI. ~10 minutes if you already own ACC on Steam.

Need a deeper dive? See [`README.md`](README.md) (full features),
[`docker/README.md`](docker/README.md) (ops cookbook), and
[`docs/architecture.md`](docs/architecture.md).

The flow: configure once, then a single command builds every image and
brings the stack up.

---

## 0. Prerequisites

| Need | Why |
|---|---|
| Linux host with Docker 24+ and the Compose v2 plugin | runs the stack |
| Steam account that owns Assetto Corsa Competizione | accServer.exe download |
| `steamcmd` on the host (or any other box) | fetch the Windows binary |
| Router port-forward for ACC game ports (see §1.5 below) | players connect from the internet |
| Public domain + TLS reverse proxy (Caddy / nginx / Tailscale Funnel) | ONLY if you want non-local admin access — local-only is fine without one |

```bash
# Arch
sudo pacman -S docker docker-compose steamcmd

# Debian / Ubuntu
sudo apt install docker.io docker-compose-plugin steamcmd

sudo systemctl enable --now docker
sudo usermod -aG docker "$USER"     # log out / back in
```

---

## 1. Clone + fetch the ACC binary

```bash
git clone <this-repo> ACCServerLinux
cd ACCServerLinux

scripts/install-acc-server.sh YOUR_STEAM_USERNAME
```

The helper runs SteamCMD with the Windows platform override, drops
`accServer.exe` under `./server/server/`, and writes the absolute path
into `docker/.env` so compose picks it up. Re-runnable; pass `--force`
to wipe + redownload. Steam Guard prompts in-terminal.

---

## 1.5 Router port-forward (game ports only)

Players reach the server over UDP + TCP directly — no NAT-traversal,
no relay. Forward the following from your public IP to the host:

| Port range | Proto | Used by | Required? |
|---|---|---|---|
| `9231`, `9233`, `9235`, … | **UDP** | gameplay datagrams (one port per instance) | ✅ |
| `9232`, `9234`, `9236`, … | **TCP** | join handshake (Steam game-server-login) | ✅ |
| `8999` | UDP | `serverList.json` LAN-discovery distribution (handbook §III.3.1) | optional |

The controller's port allocator (`instances_repo.cpp::allocateNextPortPair`)
hands out the lowest free pair starting at `(9231/9232)` with step 2,
so for N instances you forward:

```
UDP  9231 — (9231 + 2*(N-1))
TCP  9232 — (9232 + 2*(N-1))
```

Sane default: forward `UDP 9231-9330` + `TCP 9232-9330` once — covers up
to 50 instances without ever touching the router again.

The admin/control plane (HTTP on `127.0.0.1:<port>`) does NOT need to be
forwarded. It either stays local (§4 Option A) or sits behind a TLS
reverse proxy you publish on TCP 443 (§4 Option B).

---

## 2. Configure

```bash
cd docker
cp .env.example .env
$EDITOR .env
```

At minimum, set:

```
CONTROLLER_PUBLIC_BASE_URL=https://acc.example.com
CONTROLLER_FIRST_ADMIN_PASSWORD=<a real password>
ACC_BINARY_HOST_PATH=/absolute/path/to/ACCServerLinux/server/server
ACC_CFG_HOST_PATH=/srv/acc/cfg
```

To enable the Kunos lobby-keepalive feature (paused servers stay
listed in the in-game browser), also set:

```
CONTROLLER_LOBBY_KEEPALIVE_ENABLED=true
```

Then make the cfg dir writable by uid 1000:

```bash
sudo mkdir -p /srv/acc/cfg
sudo chown 1000:1000 /srv/acc/cfg
```

---

## 3. Build everything and bring it up

From `docker/`:

```bash
docker compose --profile images build      # acc-server-wine, acc-wake-proxy, acc-iptables-init, controller
docker compose up -d --build              # start controller + socket-proxy
docker compose logs -f controller          # Ctrl-C to detach
```

Stack is now running on `127.0.0.1:<CONTROLLER_HTTP_PORT>` (loopback
only by design). The `images` profile is gated out of every non-build
subcommand, so step 2's `up -d` only manages the always-on
infrastructure.

---

## 4. Access path — pick ONE

The controller binds `127.0.0.1:<port>` only. Two supported access
patterns:

### Option A — Local-only (no reverse proxy)

Fine for a single-operator deploy where the admin UI is reached
from the same host (SSH tunnel + localhost browser, or running ACC on
the same box). In `docker/.env`:

```
CONTROLLER_SECURE_COOKIE=false
```

Then visit `http://localhost:<port>` (default `8080`). Browsers drop
`Secure` cookies on plain HTTP, so the flag must be off OR the
hostname must be `localhost` exactly. Restart with
`docker compose up -d controller` after the .env edit.

### Option B — Public domain via TLS reverse proxy

Required for any non-local access (browsers don't send `Secure`
cookies over plaintext to non-`localhost` hosts). Keep
`CONTROLLER_SECURE_COOKIE=true` (the default) and front the controller
with one of:

**Caddy** (auto-HTTPS):
```
# /etc/caddy/Caddyfile
acc.example.com {
    reverse_proxy 127.0.0.1:8080
}
```

**Tailscale Funnel** (no domain needed, private):
```bash
tailscale funnel --bg 8080
```

**nginx**: see [`docker/README.md`](docker/README.md#reverse-proxy-requirement-mandatory-for-any-non-local-access)
for the snippet.

Game UDP/TCP ports (`9231+` / `9232+`) don't need TLS — players
connect direct to those via the router port-forward. Only the
admin/control plane is gated by HTTPS.

---

## 5. Log in + spawn your first instance

Open `https://acc.example.com`, log in as `admin` with the password
from `.env`. Dashboard → **New Instance** → fill in the 8 ACC config
tabs → **Create**. The controller spawns the game container +
wake-proxy sidecar; status flips to `running` within a few seconds.

Drivers connect via **Direct Connect** in ACC's Multiplayer menu, using
`acc.example.com:<udpPort>` (the UI shows the port for each instance).

---

## 6. Verify end-to-end

```bash
bash scripts/smoke-test.sh
# expect: PASS 15  FAIL 0  SKIP 0
```

Exercises stack-up → login → create → start → pause → wake → stop → delete.
Uses its own admin password and tears the stack down on success.

---

## Optional perf — kernel-DNAT publish

Touches **host-wide** Docker daemon config; affects every container the
host runs, not just this stack. Skip unless you're hosting many players
and the ~12 µs userspace docker-proxy hop matters. See
`docs/design-instance-bridge-wake-proxy.md §3` for measurements.

```bash
sudo cp docker/daemon.json.example /etc/docker/daemon.json
sudo systemctl restart docker
```

---

## Optional — supply-chain hardening

The keepalive overlay runs two short-lived images with extra privilege:
the netholder (`alpine:3.21`) and `acc-iptables-init` (root + NET_ADMIN
in a shared netns). For public deploys, pin both by SHA-256 digest in
`docker/.env`:

```bash
docker pull alpine:3.21 && docker inspect --format='{{index .RepoDigests 0}}' alpine:3.21
docker images --digests acc-iptables-init   # local build digest
```

Then in `docker/.env`:

```
CONTROLLER_NETHOLDER_IMAGE=alpine@sha256:<the digest>
CONTROLLER_IPTABLES_INIT_IMAGE=acc-iptables-init@sha256:<the digest>
```

---

## Common operations

### Update the controller after pulling new code

```bash
cd docker
docker compose build controller && docker compose up -d controller
```

The socket-proxy, running instances, and wake-proxy sidecars are
untouched.

### Update per-instance images after editing them

```bash
cd docker
docker compose --profile images build
```

Existing instance containers continue with the old image; recreate
them via the UI to pick up the new build.

### Update the ACC binary

```bash
scripts/install-acc-server.sh YOUR_STEAM_USERNAME --force
docker compose restart controller
# restart each instance in the UI to pick up the new binary
```

### Stop cleanly (preserves DB + instances)

```bash
docker compose down
```

### Wipe state — DESTRUCTIVE

```bash
docker compose down -v
# Then sweep instance containers spawned by the controller:
docker ps -aq --filter label=acc.controller.instance_id | xargs -r docker rm -f
```

---

## Troubleshooting

| Symptom | Fix |
|---|---|
| `docker compose: command not found` | Install Compose v2 plugin (see §0). |
| `No such image: acc-server-wine:latest` or `acc-wake-proxy:latest` | Run §3 image build: `cd docker && docker compose --profile images build`. |
| `bind source path does not exist` | `ACC_BINARY_HOST_PATH` / `ACC_CFG_HOST_PATH` must be **absolute** and exist. |
| `Permission denied` on cfg/<uuid> | `sudo chown 1000:1000 "$ACC_CFG_HOST_PATH"`. |
| Login form rejects valid password | Likely cookie/HTTPS — confirm reverse proxy is in front and `CONTROLLER_SECURE_COOKIE=true`. For HTTP localhost testing set `false`. |
| Server not listed in in-game lobby | Either no port-forward at the router, or `CONTROLLER_LOBBY_KEEPALIVE_ENABLED=true` not set in §2. |

More detail in [`README.md`](README.md#troubleshooting).
