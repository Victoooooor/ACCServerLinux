# acc-memreclaim

One-shot privileged sidecar that triggers cgroup-v2 memory reclaim
against a single ACC instance container after `docker pause`. Frees
the paused container's RSS to swap immediately instead of waiting for
organic memory pressure.

Opt-in via `CONTROLLER_MEMRECLAIM_ENABLED=true` in `docker/.env`.
Default OFF — paused containers stay resident until LRU + pressure
evicts them organically (which is the right behaviour at low scale on
hosts with plenty of RAM).

## Why a separate container

Cgroup-v2 `memory.reclaim` is a write-only sysfs file at
`/sys/fs/cgroup/system.slice/docker-<full-id>.scope/memory.reclaim`.
The controller has no access to `/sys` through its socket-proxy, so
the reclaim must run from a process that does. We keep that surface
to a short-lived privileged sidecar — same pattern as
`acc-iptables-init`.

## Threat model (assumes host is clean)

| Attack surface | Mitigation |
|---|---|
| Image supply chain | digest-pin in `docker/.env` (`CONTROLLER_MEMRECLAIM_IMAGE`) |
| Container runtime escape | scratch base + cap_drop ALL + no /proc + no /dev + read-only rootfs + network=none |
| Cross-cgroup mutation | single-file bind mount (NOT `/sys/fs/cgroup` wholesale) — sidecar can only write to ONE container's reclaim file |
| env var injection | `BYTES` is decimal-validated; kernel clamps reclaim to actual RSS |
| Lifetime exposure | autoRemove, ~10 ms typical runtime |
| Cap surface | `DAC_OVERRIDE` only — narrow cap that bypasses DAC on file ops; no syscall power |

Worst-case realised impact of a compromised image: write garbage to
one container's `memory.reclaim` file. Kernel ignores invalid bytes
or returns EAGAIN. No host escape primitive.

See `docs/audit-security-selfhosted.md` Round-3 entry for the full
analysis.

## Build

```sh
cd acc-memreclaim
docker build -t acc-memreclaim:latest .
```

Or via the compose `images` profile:

```sh
cd docker
docker compose --profile images build acc-memreclaim-image
```

## Manual test (without controller)

```sh
# 1. Find a paused container's cgroup file
CID=$(docker ps -a --filter status=paused --format '{{.ID}}' | head -1)
SCOPE=/sys/fs/cgroup/system.slice/docker-${CID}.scope/memory.reclaim
sudo ls -l "$SCOPE"

# 2. Run the sidecar against it
docker run --rm \
    --network=none \
    --read-only \
    --tmpfs /tmp:size=8m \
    --cap-drop ALL --cap-add DAC_OVERRIDE \
    --security-opt no-new-privileges:true \
    --memory=16m --cpus=0.1 --pids-limit=8 \
    -v "${SCOPE}:/r:rw" \
    -e BYTES=9223372036854775807 \
    acc-memreclaim:latest

# 3. Verify swap usage grew
sudo grep -E "^(anon|file)" \
    "/sys/fs/cgroup/system.slice/docker-${CID}.scope/memory.stat" | head
```

## Environment

| Var | Default | Notes |
|---|---|---|
| `BYTES` | `9223372036854775807` (max int64) | bytes to attempt to reclaim. Kernel clamps to actual reclaimable RSS; partial reclaim returns EAGAIN, which we treat as success |

## Files

```
acc-memreclaim/
├── Dockerfile          # scratch + static Go binary
├── reclaim.go          # ~30 LOC; the entire trusted code path
├── go.mod              # no external deps
└── README.md
```
