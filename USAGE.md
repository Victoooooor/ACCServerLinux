# USAGE — quick build & deploy

Shortest path from a fresh Linux host to a running ACC dedicated server
with a web UI. ~10 minutes if you already own ACC on Steam.

Need a deeper dive? See [`README.md`](README.md) (full features),
[`docker/README.md`](docker/README.md) (ops cookbook), and
[`docs/architecture.md`](docs/architecture.md).

---

## 0. Prerequisites

| Need | Why |
|---|---|
| Linux host with Docker 24+ and the Compose v2 plugin | runs the stack |
| Steam account that owns Assetto Corsa Competizione | accServer.exe download |
| `steamcmd` on the host (or any other box) | fetch the Windows binary |
| Public domain + TLS reverse proxy (Caddy / nginx / Tailscale Funnel) | sessions need HTTPS |
| Router port-forward: TCP `9232+` and UDP `9231+` to the host | players connect |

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

## 2. Build the per-instance images

One command builds all three (game container, wake-proxy sidecar,
iptables-init helper) via the compose `images` profile:

```bash
cd docker
docker compose --profile images build
```

This produces `acc-server-wine:latest`, `acc-wake-proxy:latest`, and
`acc-iptables-init:latest` — the three image tags the controller looks
for when spawning instances. The `images` profile is gated out of every
other compose subcommand, so `docker compose up -d` still only manages
the always-on infrastructure (controller + socket-proxy).

If you only need the core (no lobby-keepalive feature), skip
`acc-iptables-init`:

```bash
docker compose --profile images build acc-server-wine-image acc-wake-proxy-image
```

**Supply-chain hardening (recommended for public deploys):** the
keepalive overlay runs two short-lived images with extra privilege —
the netholder (`alpine:3.21`) and `acc-iptables-init` (root + NET_ADMIN
in a shared netns). A typo in the image name or a compromised registry
would slot a malicious image into that privileged slot. Pin both by
SHA-256 digest in `docker/.env` once you have the values you trust:

```bash
docker pull alpine:3.21 && docker inspect --format='{{index .RepoDigests 0}}' alpine:3.21
docker images --digests acc-iptables-init   # local build digest

# Then in docker/.env, e.g.:
#   CONTROLLER_NETHOLDER_IMAGE=alpine@sha256:<the digest>
#   CONTROLLER_IPTABLES_INIT_IMAGE=acc-iptables-init@sha256:<the digest>
```

---

## 3. Configure `.env`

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

Then make the cfg dir writable by uid 1000:

```bash
sudo mkdir -p /srv/acc/cfg
sudo chown 1000:1000 /srv/acc/cfg
```

To enable lobby keepalive (optional), set:

```
CONTROLLER_LOBBY_KEEPALIVE_ENABLED=true
```

---

## 4. Set `userland-proxy: false` (recommended)

Kernel DNAT instead of the userspace docker-proxy hop. Drops UDP latency
to ≈ host-net.

```bash
sudo cp docker/daemon.json.example /etc/docker/daemon.json
sudo systemctl restart docker
```

---

## 5. Bring it up

```bash
cd docker
docker compose up -d --build
docker compose logs -f controller       # Ctrl-C to detach
```

Stack is now running on `127.0.0.1:8080` (loopback only by design).

---

## 6. Stand up a TLS reverse proxy

Required — sessions use `Secure; SameSite=Strict` cookies. Pick one:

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

---

## 7. Log in + spawn your first instance

Open `https://acc.example.com` (or whatever you set), log in as `admin`
with the password from `.env`. Dashboard → **New Instance** → fill in
the 8 ACC config tabs → **Create**. The controller spawns the game
container + wake-proxy sidecar; status flips to `running` within a few
seconds.

Drivers connect via **Direct Connect** in ACC's Multiplayer menu, using
`acc.example.com:<udpPort>` (the UI shows the port for each instance).

---

## 8. Verify end-to-end

```bash
bash scripts/smoke-test.sh
# expect: PASS 15  FAIL 0  SKIP 0
```

Exercises stack-up → login → create → start → pause → wake → stop → delete.
Uses its own admin password and tears the stack down on success.

---

## Common operations

### Update the controller after pulling new code

```bash
cd docker
docker compose build controller && docker compose up -d controller
```

The socket-proxy, running instances, and wake-proxy sidecars are
untouched.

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
| `No such image: acc-server-wine:latest` | Run §2 (build the image + retag). |
| `No such image: acc-wake-proxy:latest` | Same — `udp-wake-proxy` step. |
| `bind source path does not exist` | `ACC_BINARY_HOST_PATH` / `ACC_CFG_HOST_PATH` must be **absolute** and exist. |
| `Permission denied` on cfg/<uuid> | `sudo chown 1000:1000 "$ACC_CFG_HOST_PATH"`. |
| Login form rejects valid password | Likely cookie/HTTPS — confirm reverse proxy is in front and `CONTROLLER_SECURE_COOKIE=true`. For HTTP localhost testing set `false`. |
| Server not listed in in-game lobby | Either no port-forward at the router, or paused-instance heartbeat isn't running (enable §3 `CONTROLLER_LOBBY_KEEPALIVE_ENABLED=true` + §2 acc-iptables-init build). |

More detail in [`README.md`](README.md#troubleshooting).
