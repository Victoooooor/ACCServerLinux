# ACCServerLinux

Self-hosted Assetto Corsa Competizione dedicated server on Linux via Docker + Wine, with on-demand wake/sleep to minimize idle cost.

## Goals

- Run ACC dedicated server on headless Linux (no display)
- Zero Steam credentials on server (binary acquired off-box)
- Pause when idle, wake on first packet (sub-second resume)
- Public domain access for direct-connect joins
- Reproducible via docker-compose

## Stack

- Docker + Wine (headless via xvfb-run, baked into image)
- `lazytainer` for wake-on-traffic + pause-on-idle
- zram swap for paused-state RAM recovery
- Optional: accweb UI for multi-instance management

## Constraints

- ACC server is Windows-only binary (no native Linux build from Kunos)
- Binary requires Steam ownership of ACC; download elsewhere, copy in
- Cold start ~15-30s; pause/unpause <1s
- On-demand servers don't appear in public lobby browser (direct-connect only)

## Repo layout

```
docker/        # compose files, Dockerfile if needed
server/        # ACC server binary + cfg/ (gitignored, mounted at runtime)
scripts/       # idle watchdog, wake webhook, install helpers
systemd/       # service units (alternative to compose)
docs/          # research notes, sizing, gotchas
```

## Status

Research phase. Not yet deployed.
