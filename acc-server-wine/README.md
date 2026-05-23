# acc-server-wine

Per-instance container image for running the **Assetto Corsa Competizione
dedicated server** (`accServer.exe`, Windows-only) on Linux, headless, via
**Wine64 + Xvfb**. One container per ACC instance; pause/wake handled by
the paired **`acc-wake-proxy`** UDP sidecar on the `acc-instances`
Docker bridge (see [`../udp-wake-proxy/`](../udp-wake-proxy/) and
[`../docs/architecture.md`](../docs/architecture.md)).

This image is intentionally **stateless** — the binary, the configuration
files, and the Wine prefix all live on volumes mounted at run time. Nothing
about a particular server instance is baked into the image.

## Why this design

The controller (see `../docs/architecture.md`) spawns one container per
ACC server instance via the Docker Engine API. That model needs an image
that:

- Starts up with no instance-specific state inside it.
- Binds the ACC binary read-only from a host directory the user rsync'd
  from a Windows/Steam install (Kunos licensing forbids redistribution,
  so the binary cannot live in this image).
- Persists its Wine prefix across container restarts so cold-start delay
  (~15–30 s for `wineboot --init`) is paid only once per instance.
- Cleans up cleanly under `docker pause` / `docker stop` so the
  wake-proxy sleep/wake cycle works.

`tini` runs as PID 1 (`-g` forwards signals to the whole process group) so
Xvfb, `wineserver`, and `accServer.exe` all receive SIGTERM properly.

## Build

```sh
docker build -t acc-server-wine:dev .
```

A successful build produces an image around ~1.1 GB (debian:12-slim +
wine + wine64 + xvfb + winbind dominates the size; this is unavoidable
while staying on mainstream Debian Wine packages without a custom
multi-stage Wine build). If size matters more than wineboot reliability,
swapping the base for `debian:12-slim` with i386 disabled and pruning
the winbind dependency trims roughly 200 MB at the cost of needing a
custom apt invocation pattern.

## Run (manual, for testing)

The controller will normally do this for you, but a manual smoke test:

```sh
docker network create acc-instances 2>/dev/null || true
docker run --rm \
  --network acc-instances \
  -v /srv/acc/binary:/opt/server/binary:ro \
  -v acc-cfg-test:/opt/server/cfg \
  -v acc-wine-test:/home/acc/.wine \
  acc-server-wine:dev
```

(In production the controller spawns the container with
`networkMode=acc-instances` and the paired `acc-wake-proxy` sidecar
owns the host-port publish. With the lobby-keepalive feature on, the
controller instead joins the netholder pause container's netns —
`networkMode=container:netholder-<id>` — so an `iptables` OUTPUT DNAT
rule installed by a one-shot init container can intercept the Kunos
lobby TCP. See [`../acc-iptables-init/README.md`](../acc-iptables-init/README.md)
and [`../docs/server-roundtrips.md`](../docs/server-roundtrips.md).)

Volume conventions (match what the controller expects):

| Mount point             | Mode | Purpose                                       |
|-------------------------|------|-----------------------------------------------|
| `/opt/server/binary`    | RO   | The ACC dedicated server install (`accServer.exe` + DLLs) |
| `/opt/server/cfg`       | RW   | Per-instance `settings.json`, `event.json`, etc. + `log/` + `results/` |
| `/home/acc/.wine`       | RW   | Per-instance Wine prefix cache               |

Exposed ports (defaults, override at deploy time):

- `9231/udp` — game traffic
- `9232/tcp` — game traffic
- `9600/tcp` — ACC HTTP admin

## Smoke test the entrypoint without the binary

```sh
docker run --rm acc-server-wine:dev
```

Expected: Xvfb starts, wineboot initialises the prefix, then the
entrypoint prints a clear `accServer.exe not found` error and exits with
code 1. This proves the runtime works end-to-end before you bother
mounting a real binary.

## Expected (harmless) startup noise

You will see two messages on every cold start that look alarming but are not:

- `_XSERVTransmkdir: ERROR: euid != 0,directory /tmp/.X11-unix will not be created.`
  — Xvfb running as non-root cannot `mkdir` `/tmp/.X11-unix`. It already
  exists in the base image (mode 1777), so Xvfb proceeds normally.

- `wine: failed to open L"C:\\windows\\syswow64\\rundll32.exe": c0000135` /
  `it looks like wine32 is missing`. — Debian's `wine` package would
  normally pair with `wine32:i386` via multiarch. We skip the 32-bit
  stack because `accServer.exe` is 64-bit and `wine32` roughly doubles
  the image size. Wine prints a one-time complaint at `wineboot --init`
  and then completes (`configuration ... has been updated.`).

If either condition were actually fatal, `wineboot` would exit non-zero
and the entrypoint would bail with code 3.

## Notes & caveats

- **Acquire the binary separately.** Use SteamCMD on a separate box,
  rsync `accServer.exe` + DLLs to `/srv/acc/binary/`. App id `1430110`.
- **`PREM_DISCONNECT` must be `0`** in `settings.json` when running under
  Wine — the secure-disconnect handshake doesn't work with Wine's
  networking shim. (See accweb wiki for background.)
- **First start is slow.** `wineboot --init` is paid once per Wine prefix
  volume; subsequent starts skip it (the entrypoint checks for
  `system.reg`). Cold ~15–30 s, warm <5 s.
- **Single-user image.** Built-in user is `acc:acc` UID/GID `1000:1000`.
  The controller's volumes must be writable by that UID, or the
  controller should pass `--user $(id -u):$(id -g)`.
- **Wine version is whatever Debian 12 ships** (currently Wine 8.x).
  Pinning Wine more tightly would require a custom apt repo; not worth
  the maintenance burden for now. If ACC ever breaks on a Wine bump,
  pin the Debian point release in the `FROM` line.
- **`mscoree` and `mshtml` are stubbed via `WINEDLLOVERRIDES`** so
  wineboot doesn't pop the Mono/Gecko install prompts on cold start in a
  headless container.
- **Network model:** runs on the `acc-instances` Docker bridge (NOT
  host-net). The `udp-wake-proxy` sidecar owns the host port publish
  and NATs UDP to this container. `userland-proxy:false` in
  `/etc/docker/daemon.json` keeps published-port latency at kernel-DNAT
  speed — measured equivalent to the old host-net path. See
  [`../docs/design-instance-bridge-wake-proxy.md`](../docs/design-instance-bridge-wake-proxy.md)
  for the rationale.
- **Lobby-keepalive overlay (optional, opt-in):** when
  `CONTROLLER_LOBBY_KEEPALIVE_ENABLED=true`, the controller joins this
  container into a long-lived `netholder-<id>` pause container's netns
  (`networkMode=container:netholder-<id>`). A one-shot init container
  with `CAP_NET_ADMIN` installs an `iptables` OUTPUT DNAT rule there
  redirecting `131.153.158.178:909` into the wake-proxy's Kunos relay,
  so a paused server can keep its lobby listing by replaying ACC's
  static heartbeat. This container keeps `cap_drop ALL` throughout.

- **HEALTHCHECK is suppressed for controller-spawned containers.** The
  Dockerfile defines a `HEALTHCHECK CMD bash -c "exec 3<>/dev/tcp/
  127.0.0.1/${ACC_TCP_PORT}"` every 30 s, useful when an operator runs
  this image standalone (no controller, no wake-proxy). The controller
  emits `Config.Healthcheck = {"Test": ["NONE"]}` on every
  `containers/create` for this image, so spawned instances DO NOT run
  the healthcheck. Reason: Docker 29 on cgroup-v2 hosts implicitly
  unfreezes the freezer cgroup to launch the healthcheck's
  `docker exec`, which defeats `docker pause` — paused instances would
  bounce paused→running every 30 s with no controller audit trail. See
  `docs/server-roundtrips.md §E.1` finding W1 and commit `b6c6f43`.

## Files

```
acc-server-wine/
  Dockerfile          # debian:12-slim + wine64 + xvfb + tini
  entrypoint.sh       # xvfb -> wineboot -> wine64 accServer.exe
  .dockerignore       # keeps build context minimal
  README.md           # this file
  test/
    build-and-check.sh  # build + minimal runtime sanity check
```
