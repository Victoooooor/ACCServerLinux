# ACCServerLinux

Self-hosted Assetto Corsa Competizione dedicated server stack for Linux.
Web UI + REST/WS API spawns ACC server instances on demand, each in its
own Docker container, with per-instance wake-on-packet sleep to keep idle
cost low.

**Just want to deploy?** See [`USAGE.md`](USAGE.md) — the shortest path
from a fresh host to a running server.

```
Browser ─► controller (C++ Drogon, port 8080)
              │
              │ Docker Engine API (verb-restricted via Tecnativa proxy)
              ▼
     ┌────────────────────────┐
     │  acc-server-wine × N   │  ← spawned per league/event
     │  (Wine + accServer.exe)│
     └────────────────────────┘
     ┌────────────────────────┐
     │  udp-wake-proxy × N    │  ← pauses sibling on idle, wakes on packet
     └────────────────────────┘
```

## What this gives you

- **Headless ACC dedicated servers on Linux** (Kunos ships only a Windows
  binary; this stack runs it under Wine inside per-instance containers).
- **Browser UI** for creating, editing, starting, pausing, deleting
  instances. Live console log streaming over WebSocket. Full ACC
  `event.json` / `entrylist.json` / `bop.json` editors.
- **Auto-pause on idle, wake on first UDP packet** via a lightweight
  UDP wake-proxy sidecar — sub-second resume, near-zero idle CPU/RAM.
- **Real auth from day one**: bcrypt + sessions + rate-limit + audit log +
  RBAC (admin / mod / viewer) + optional TOTP.
- **Reverse-proxy-friendly**: controller serves SPA + REST + WS on a
  single port behind whatever TLS terminator you prefer.

## Quick start

### 1. Prerequisites (Arch example, adjust for your distro)

```bash
sudo pacman -S docker docker-compose oath-toolkit steamcmd
sudo systemctl enable --now docker
sudo usermod -aG docker "$USER"   # log out / back in to pick up the group
```

### 2. Clone + fetch the ACC server binary

The dedicated server is a Windows-only Steam Tool (App ID `1430110`)
that requires Steam ownership of ACC. Linux Steam clients only download
runtime stubs — you must force the Windows variant via SteamCMD.

```bash
git clone <this-repo> && cd ACCServerLinux
scripts/install-acc-server.sh YOUR_STEAM_USERNAME
```

The helper runs SteamCMD with the Windows platform override, lands
`accServer.exe` in `server/server/`, and upserts the resolved absolute
path into `docker/.env` so `docker compose up` picks it up without
further editing. Re-runnable; pass `--force` to wipe + re-download.

Steam Guard prompts in-terminal. Manual equivalent if you'd rather:

```bash
steamcmd \
  +@sSteamCmdForcePlatformType windows \
  +force_install_dir "$PWD/server" \
  +login YOUR_STEAM_USERNAME \
  +app_update 1430110 validate \
  +quit
```

### 3. Configure

```bash
cd docker
cp .env.example .env
$EDITOR .env       # set CONTROLLER_FIRST_ADMIN_PASSWORD,
                   # ACC_BINARY_HOST_PATH=<absolute path to server/server>,
                   # ACC_CFG_HOST_PATH=<absolute path; default /srv/acc/cfg>

sudo mkdir -p "$(grep '^ACC_CFG_HOST_PATH=' .env | cut -d= -f2)"
sudo chown 1000:1000 "$(grep '^ACC_CFG_HOST_PATH=' .env | cut -d= -f2)"
```

### 4. Build everything and bring it up

```bash
docker compose --profile images build      # builds acc-server-wine,
                                           # acc-wake-proxy,
                                           # acc-iptables-init,
                                           # accservercontroller
docker compose up -d --build              # starts controller + socket-proxy
docker compose logs -f controller
```

The `images` profile is gated out of every non-build compose
subcommand, so `up -d` only manages the always-on infrastructure. The
controller spawns per-instance containers (game + wake-proxy + optional
netholder/iptables-init) from those images at runtime.

Visit `http://localhost:8080` and log in as `admin` with the password
you set in `.env`. The dashboard is empty until you create your first
instance.

### 5. Verify end-to-end with the smoke script

```bash
bash scripts/smoke-test.sh
# expect: PASS 15  FAIL 0  SKIP 0
```

The smoke test exercises the full lifecycle: stack up → login →
create instance → start → pause → wake → stop → delete. It uses its
own admin password and tears the stack down on success.

## Port requirements

ACCServerLinux uses two distinct traffic classes, allocated and bound
on the same public IP:

| Port range | Protocol | Service | Required? |
|---|---|---|---|
| `8080` (or your reverse-proxy 443) | TCP | Controller web UI + REST + WS | ✅ |
| `9231` / `9232` | UDP / TCP | First ACC instance (game traffic) | ✅ per instance |
| `9233` / `9234` | UDP / TCP | Second ACC instance | per instance |
| `9235` / `9236` | UDP / TCP | Third ACC instance | per instance |
| ... | UDP / TCP | (allocator base+2N) | ... |
| `8999` | UDP | LAN-discovery server-list response | only if using `serverList.json` distribution path |

### Allocation rules

The controller's port allocator
(`controller/src/db/repositories/instances_repo.cpp::allocateNextPortPair`)
walks the `instances` table and reserves the lowest free `(udp, tcp)`
pair starting at `9231/9232`. Each instance owns one pair exclusively;
DB unique constraints prevent collisions. Default step = 2 per
instance. Pair is never reused until the instance row is deleted.

### Firewall

For a public-domain deploy, open at least:

```
UDP 9231-9330          ← ACC game UDP for up to 50 instances (REQUIRED)
TCP 9232-9330          ← ACC game TCP handshake             (REQUIRED)
TCP 443                ← only if you expose the admin UI through a TLS
                         reverse proxy. Skip for local-only admin.
UDP 8999               ← optional, only if using `serverList.json` league
                         distribution (handbook §III.3.1)
```

Adjust the upper bound by how many concurrent ACC instances you expect
to host.

### How drivers connect

Two viable paths (both work):

1. **Direct Connect with hostname**: drivers paste `acc.example.com:9231`
   (or whatever port the controller UI shows for that instance) into ACC's
   Multiplayer → Direct Connect dialog. ACC resolves the DNS and dials
   the socket. Nothing to install client-side.
2. **`serverList.json` distribution**: distribute a JSON file containing
   `{"leagueServerIP": "acc.example.com"}` for drivers to drop into
   `~/Documents/Assetto Corsa Competizione/Config/`. ACC's
   "Multiplayer → LAN Servers" tab will then list every instance you
   host (cleaner UX once you have multiple). Requires UDP 8999 open AND
   `lanDiscovery=1` per instance.

For 1-5 instances, Direct Connect is enough. For 10+ or for league
admin workflows, `serverList.json` distribution wins. Both can coexist.

## Operations

### Update the controller after a code change

```bash
cd docker
docker compose build controller && docker compose up -d controller
```

The socket-proxy, running ACC instances, and wake-proxy sidecars are
left untouched.

### Update the ACC server binary

```bash
steamcmd +@sSteamCmdForcePlatformType windows \
  +force_install_dir "$REPO_ROOT/server" +login YOU \
  +app_update 1430110 validate +quit
docker compose restart controller       # picks up new binary on next instance spawn
```

Existing running instances continue with the old binary; restart them
individually via the UI to pick up the new version.

### Stop cleanly

```bash
docker compose down       # leaves named volumes + instance containers intact
docker compose down -v    # DESTRUCTIVE — wipes the SQLite DB
```

`docker compose down` does NOT remove dynamic ACC instance containers
or their wake-proxy sidecars; they were spawned by the controller, not
by compose. Either delete them from the UI before `down`, or sweep with
`docker ps --filter label=acc.controller.instance_id` + `docker rm`.

### Access patterns

The controller binds `127.0.0.1:<port>` only. Two supported access
patterns:

**Local-only** — for a single-operator box where the admin UI is reached
from the same host (SSH tunnel + localhost browser, or running ACC on
the same machine). Set `CONTROLLER_SECURE_COOKIE=false` in
`docker/.env` and access via `http://localhost:8080`. No reverse proxy
needed. Cookies have `Secure` removed so plain-HTTP localhost works.

**Non-local via TLS reverse proxy** — for any access beyond the host.
Keep `CONTROLLER_SECURE_COOKIE=true` (default) and put Caddy / nginx /
Tailscale Funnel in front. Cookies are `Secure; SameSite=Strict`, so
browsers refuse to round-trip the session over plain HTTP to anything
other than `localhost`.

Game UDP/TCP ports (`9231+` / `9232+`) don't need TLS — players connect
direct to those via the router port-forward. Only the admin/control
plane is gated by HTTPS in the non-local pattern.

## Build from source (without Docker)

For development on the C++ backend or React SPA:

```bash
# Backend
sudo pacman -S cmake ninja gcc jsoncpp sqlite openssl oath-toolkit
cd controller
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build          # 233 tests, all should pass

# Frontend
cd web
npm install
npm run dev                     # http://localhost:5173, proxies /api + /ws → :8080
npm run build                   # produces web/dist for the controller image
```

`controller/build/controller` is a usable binary if you set the right env
vars and have a docker-socket-proxy reachable.

## Architecture

See [`docs/architecture.md`](docs/architecture.md) for the full topology,
container roles, instance lifecycle, SQL schema, and rationale tables.

Highlights:

- **Backend**: C++20 + Drogon (HTTP/WS framework with coroutines), SQLite
  via raw sqlite3 wrapper, OpenSSL for crypto, oath-toolkit for TOTP.
- **Frontend**: React 18 + Vite + Tailwind v4 + shadcn/ui + TanStack
  Query + Zustand + zod + react-hook-form.
- **Per-instance container**: Debian-slim + wine64 + xvfb + tini,
  mounting accServer.exe RO and a per-instance config dir RW.
- **Docker access**: through Tecnativa socket-proxy with a verb
  allowlist (no exec, no build, no host bind mutation) — controller
  compromise should not pop a shell on the host.

## Audits

Pre-build audits of the existing community tool `accweb` informed our
greenfield design decisions:

- [`docs/audit-ux.md`](docs/audit-ux.md) — what UX patterns to lift
- [`docs/audit-security.md`](docs/audit-security.md) — security grade D,
  findings that drove our day-one auth model
- [`docs/audit-codebase.md`](docs/audit-codebase.md) — code quality
  grade C-, modules worth lifting (config struct shapes, log parser
  regexes, encoding helpers)

## Per-component docs

- [`USAGE.md`](USAGE.md) — shortest build + deploy path
- [`controller/README.md`](controller/README.md) — C++ build, layout,
  conventions
- [`web/README.md`](web/README.md) — SPA dev/build, page inventory
- [`acc-server-wine/README.md`](acc-server-wine/README.md) — instance
  image, Wine version, env, troubleshooting
- [`udp-wake-proxy/README.md`](udp-wake-proxy/README.md) — Go sidecar:
  UDP NAT + TCP forward + Kunos lobby relay + control HTTP
- [`acc-iptables-init/README.md`](acc-iptables-init/README.md) —
  one-shot CAP_NET_ADMIN init for the netholder netns (lobby keepalive)
- [`docker/README.md`](docker/README.md) — compose stack, security
  notes, operations cookbook
- [`docs/architecture.md`](docs/architecture.md) — full topology +
  lifecycle + SQL schema
- [`docs/server-roundtrips.md`](docs/server-roundtrips.md) —
  byte-level reference for every protocol the stack participates in

## Troubleshooting

**Smoke test PASS 0 FAIL 1 (`docker compose` not found)**
Install the v2 plugin: `sudo pacman -S docker-compose` (Arch) or
`sudo apt install docker-compose-plugin` (Debian/Ubuntu).

**Smoke test fails at `create-instance` with `No such image: acc-server-wine:latest`** or `acc-wake-proxy:latest`
Build the per-instance images via the compose profile:
`cd docker && docker compose --profile images build`.

**`Permission denied` creating `/srv/acc/cfg/<uuid>`**
The cfg host dir must be writable by uid 1000:
`sudo chown 1000:1000 "$ACC_CFG_HOST_PATH"`.

**`bind source path does not exist`**
`ACC_BINARY_HOST_PATH` and `ACC_CFG_HOST_PATH` must be **absolute** paths
that exist on the host — the controller emits these verbatim in bind
specs, and the Docker daemon resolves them on the host side.

**Controller logs are empty in `docker logs`**
Drogon's async logger doesn't flush to the container stdout pipe in
some configurations. Use `docker inspect <container>` → `LogPath`, or
check the response body of failing requests (500 responses include the
exception message).

## Security

- All passwords bcrypt-hashed; constant-time compare via the bcrypt lib
- Session cookies are HttpOnly + Secure + SameSite=Strict; no `?token=`
  query-param fallback
- Login rate-limited 5 fails / 5 min per IP
- Audit log records every state-changing action with user + IP + ts
- TOTP enrollable per user (RFC 6238 via oath-toolkit)
- Container runs as non-root (uid 1000); capabilities dropped
- Docker socket access mediated by Tecnativa proxy — no `exec`, `build`,
  or host-bind mutation
- ACC binary mounted read-only into every container

For production internet exposure, sit Caddy / Tailscale Funnel in front
for TLS termination + IP allow-listing. Detailed security analysis in
[`docs/audit-security.md`](docs/audit-security.md).

## License

ACCServerLinux is licensed under the **Apache License, Version 2.0** —
see [`LICENSE`](LICENSE) for the full text and [`NOTICE`](NOTICE) for
attribution + third-party citations.

**TL;DR for forks:**

- You can use, modify, redistribute, run commercially, even close-source
  derivative works.
- You must:
  1. Keep the copyright notice in every source file (SPDX header already
     does this).
  2. Ship a copy of [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE) with any
     redistribution.
  3. Clearly state what you changed (Apache 2.0 §4(b)).
  4. Honour the patent grant + termination clauses (§3).
- You should (request beyond the license):
  - Retain a visible attribution link to this project in your fork's
    README and/or top-level docs. The `NOTICE` file already carries the
    canonical URL; copying that line into your README satisfies the ask.

The reason for Apache 2.0 over MIT: this stack lives near a few real
risks (closed-source `accServer.exe` parsing public UDP, Docker
privilege boundary, lobby-MITM relay). The Apache patent-grant and
NOTICE-propagation clauses make it easier for downstreams to depend on
the project without legal ambiguity and easier for upstream to receive
credit when a fork goes commercial.
