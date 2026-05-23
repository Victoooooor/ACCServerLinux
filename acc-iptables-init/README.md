# acc-iptables-init

One-shot helper container that installs a single iptables OUTPUT DNAT rule
so that accServer.exe's outbound TCP to Kunos's lobby endpoint
(`131.153.158.178:909`) is redirected into the wake-proxy sidecar on the
same Docker bridge.

The wake-proxy then MITMs the TCP: it pass-throughs while accServer is
running, and emits the static ACC heartbeat itself while accServer is
paused. The result: a paused server stays listed in the Kunos lobby
without the controller ever faking a registration. See
`udp-wake-proxy/kunos.go` for the relay side.

## Why a separate, privileged-but-short-lived container?

The interception requires `CAP_NET_ADMIN` (kernel netfilter writes). The
goal is to keep the long-lived game container (`acc-server-wine`) at
`cap_drop ALL` and never grant it `NET_ADMIN`. The cleanest way to add a
single iptables rule into the game container's network namespace without
giving the game container the cap is to:

1. Start a long-lived **netholder** pause container on the
   `acc-instances` bridge with a network alias of
   `acc-instance-<uuid>` (so the existing wake-proxy DNS still resolves).
2. Run **this image** as a one-shot init container that joins the
   netholder's netns (`--network=container:netholder-<uuid>`) with
   `--cap-add NET_ADMIN`. It installs the DNAT rule and exits.
3. Start the **actual instance container** with
   `--network=container:netholder-<uuid>` and unchanged `cap_drop ALL`.
   It inherits the netholder's netns — and therefore the iptables rule —
   without holding the cap itself.

The privileged process lifetime is bounded to ~50ms (DNS resolve + one
iptables call). `setup.sh` is small and fully auditable.

## Build

```sh
cd acc-iptables-init
docker build -t acc-iptables-init:latest .
```

### Pin the image by digest (recommended)

This container is the ONLY one in the stack that runs with `NET_ADMIN`
in a netns the long-lived game container also joins. A typo'd image
name or a compromised registry sourcing `acc-iptables-init:latest`
would slot a malicious image into that privileged slot. Pin the image
the controller pulls by SHA-256 digest in `docker/.env`:

```sh
# After building locally:
docker images --digests acc-iptables-init

# Then in docker/.env:
CONTROLLER_IPTABLES_INIT_IMAGE=acc-iptables-init@sha256:<digest>
```

The netholder image (`alpine:3.21`) and the wake-proxy image
(`acc-wake-proxy:latest`) deserve the same treatment for the same
reason — they sit on the trust path that the keepalive overlay relies
on. See [`../USAGE.md` §2](../USAGE.md#2-build-the-per-instance-images).

## Manual smoke test

```sh
# 1. netholder
docker run -d --name netholder-demo --network acc-instances \
    --network-alias acc-instance-demo alpine:3.21 sleep infinity

# 2. wake-proxy on the same bridge listening on :9090 (placeholder)
docker run -d --name wake-proxy-demo --network acc-instances \
    -e KUNOS_RELAY_LISTEN=0.0.0.0:9090 -e PROXY_UPSTREAM_HOST=acc-instance-demo \
    acc-wake-proxy:latest

# 3. init: joins netholder's netns and installs the rule
docker run --rm --network=container:netholder-demo --cap-add NET_ADMIN \
    -e WAKE_PROXY_HOST=wake-proxy-demo acc-iptables-init:latest

# 4. verify the rule landed in the netholder's netns
docker run --rm --network=container:netholder-demo --cap-add NET_ADMIN \
    alpine:3.21 sh -c 'apk add -q iptables && iptables -t nat -S OUTPUT'
# Expect: -A OUTPUT -d 131.153.158.178/32 -p tcp -m tcp --dport 909 -j DNAT --to-destination <wake-proxy-ip>:9090
```

## Environment

| Var               | Default                | Notes                                                       |
|-------------------|------------------------|-------------------------------------------------------------|
| `WAKE_PROXY_HOST` | *(required)*           | Docker DNS name of the wake-proxy sidecar on the bridge.    |
| `KUNOS_IP`        | `131.153.158.178`      | Kunos lobby IP captured 2026-05-22. Override only for tests.|
| `KUNOS_PORT`      | `909`                  | Kunos lobby TCP port.                                       |
| `WAKE_PROXY_PORT` | `9090`                 | Must match the sidecar's `KUNOS_RELAY_LISTEN` port.         |

## What's intentionally NOT in here

* No cleanup logic. Rules in the netholder's netns die when the netholder
  exits — the controller deletes the netholder on instance remove. No
  separate cleanup container needed.
* No persistent state. Idempotent re-run handled by `iptables -C` test
  before `-A` append, so the controller can re-run the init on every
  instance start without stacking duplicates.
* No support for multiple Kunos IPs. If Kunos ever uses a pool, set
  `KUNOS_IP` per controller and run multiple inits (or extend the script
  to iterate a comma-separated list).
