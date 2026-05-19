# lazytainer-fork

Local fork of [vmorganp/Lazytainer](https://github.com/vmorganp/Lazytainer) with a
small patch that lets lazytainer run with `--network=host` — required for our
per-instance sidecar to sniff packet counters on the host's primary NIC.

## What changed

`src/lazytainer.go::configureFromLabels()` now honors two env overrides for
self-discovery:

- `LAZYTAINER_SELF_NAME` — matches `container.Names` (with optional leading `/`).
- `LAZYTAINER_SELF_ID`   — matches `container.ID` via prefix.

Upstream relies on `os.Hostname()` matching the container's short ID. Under
`--network=host`, Docker sets the container's hostname to the HOST's hostname,
so the upstream lookup misses and panics with
`index out of range [0] with length 0`.

Our `SidecarManager` passes `LAZYTAINER_SELF_NAME=<container_name>` at create
time so the patched binary can find itself.

## Build

```sh
docker build -t acc-lazytainer:latest .
```

The controller defaults `SidecarManager::imageRef` to `acc-lazytainer:latest`.

## Upstream attribution

Original code MIT-licensed by vmorganp. See `LICENSE` for the upstream notice.
The diff vs upstream master is tiny; consider opening an upstream PR if a
similar feature isn't merged by the time you're reading this.
