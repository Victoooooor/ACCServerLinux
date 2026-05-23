# udp-wake-proxy

Per-instance sidecar that replaces lazytainer. Small static Go binary on
distroless/static, runs on the `acc-instances` Docker bridge next to its
paired ACC server. Roles:

1. **Publish** the instance's host UDP + TCP ports (owning the host port
   binding, so the game container itself has no host publish).
2. **NAT** inbound UDP to the bridged instance via per-source-port flow
   table; **forward** inbound TCP through.
3. **Idle / wake**: on no inbound traffic for `PROXY_IDLE_TIMEOUT`
   seconds, POST the controller's token-gated `/api/internal/.../pause`
   callback. On first qualifying inbound packet while paused, POST
   `/wake`. The wake decision is debounced.
4. **Browser-ping echo** (`nat.go::isBrowserPingProbe`): the 7-byte
   `0x17 <nonce> 0x00 <udpPort LE>` ACC server-browser latency probe
   is echoed locally — does **not** wake the instance.
5. **Kunos lobby keepalive** (optional, opt-in via
   `KUNOS_RELAY_LISTEN`): MITM the outbound TCP that the game container
   sends to `131.153.158.178:909`. While running, bytes pass through
   transparently. While paused, the relay emits the static 16-byte
   ACC heartbeat itself, keeping the registered server listed in the
   in-game lobby. Bytes from Kunos during pause are dropped (they ACK
   our own heartbeats).
6. **Control HTTP** (optional, opt-in via `WAKE_PROXY_CONTROL_LISTEN`):
   token-gated `POST /pause` / `POST /wake` so the controller can
   force the relay into keepalive mode on a UI-initiated pause. See
   `control_http.go` and `docs/server-roundtrips.md §D.6`.

The full byte-level protocol reference (Kunos lobby framing, heartbeat
shape, browser-ping wire format, every internal callback) lives in
[`../docs/server-roundtrips.md`](../docs/server-roundtrips.md).

## Hardening posture

- distroless/static base, no shell, no package manager.
- `USER nonroot:nonroot` (the controller's sidecar spec also forces
  `user 65534:65534` and `cap_drop ALL`, `no-new-privileges:true`,
  `read_only` rootfs + `/tmp` tmpfs).
- No Docker socket. No host-net. No NET_RAW / NET_ADMIN. Pause/wake
  control is delegated to the controller via the token-gated HTTP
  callbacks; the proxy has no Docker API path.

## Build

```sh
cd udp-wake-proxy
docker build -t acc-wake-proxy:dev .
docker tag acc-wake-proxy:dev acc-wake-proxy:latest
```

The controller's default sidecar image is `acc-wake-proxy:latest`.

## Tests

```sh
cd udp-wake-proxy
go test -race -timeout 60s ./...
```

Coverage: see [`../docs/test-plan-lobby-keepalive.md §1.1`](../docs/test-plan-lobby-keepalive.md).

## Environment

| Var | Required | Default | Notes |
|---|---|---|---|
| `PROXY_UPSTREAM_HOST` | yes | — | Docker DNS name of the upstream container on `acc-instances`. Under lobby keepalive the controller passes `netholder-<id>` instead of `acc-instance-<id>`. |
| `PROXY_LISTEN_UDP` | yes (when UDP wanted) | — | host UDP port (e.g. `9231`). |
| `PROXY_LISTEN_TCP` | yes (when TCP wanted) | — | host TCP port. |
| `PROXY_UPSTREAM_UDP` | — | `$PROXY_LISTEN_UDP` | port on upstream. |
| `PROXY_UPSTREAM_TCP` | — | `$PROXY_LISTEN_TCP` | port on upstream. |
| `PROXY_IDLE_TIMEOUT` | — | `1800` | seconds of no inbound traffic before pause callback fires. |
| `PROXY_FLOW_IDLE` | — | `120` | per-flow UDP idle eviction (seconds). |
| `LAZYTAINER_WAKE_CALLBACK_URL` | — | — | controller's wake endpoint (env name kept for parity). |
| `LAZYTAINER_PAUSE_CALLBACK_URL` | — | — | controller's pause endpoint. |
| `LAZYTAINER_CALLBACK_TOKEN` | — | — | 256-bit hex; included as `X-Lazytainer-Token` on every callback and required by the control-http server to gate `/pause` and `/wake`. |
| `KUNOS_RELAY_LISTEN` | — | — | e.g. `0.0.0.0:9090`; enables the Kunos lobby relay (kunos.go). |
| `KUNOS_UPSTREAM` | — | `131.153.158.178:909` | real Kunos endpoint; override only for tests. |
| `KUNOS_HEARTBEAT_INTERVAL` | — | `30` | seconds between static heartbeats while paused. |
| `WAKE_PROXY_CONTROL_LISTEN` | — | — | e.g. `0.0.0.0:9091`; enables token-gated HTTP control. Refuses to start if `LAZYTAINER_CALLBACK_TOKEN` is empty. |

## Files

```
main.go            wires env → Control + NAT + TCPProxy + KunosRelay + control-http
nat.go             UDP NAT + per-flow table + browser-ping echo classifier
tcpproxy.go        TCP forwarder + OnInbound hook (wake-discriminated)
control.go         idle / wake state machine, callback HTTP poster
control_http.go    token-gated POST /pause + /wake for controller-driven keepalive
kunos.go           Kunos:909 TCP MITM relay (pass-through + heartbeat-on-pause)
*_test.go          unit tests (race-clean)
Dockerfile         multi-stage build → distroless/static
```

## Wake-trigger semantics (what causes OnInbound to fire)

The wake-proxy fires the wake callback only on inputs that look like
real game traffic, NOT every accept / datagram:

- **UDP** (`nat.go`): every non-probe datagram on the listen port fires
  OnInbound. The "browser-ping probe" classifier filters the 7-byte
  ACC server-browser latency echo (byte 0 = `0x17`, bytes 5-6 =
  listenPort LE) and answers it locally. Byte 4 is a flag the original
  recon assumed was always `0x00`; live LAN captures (2026-05-23) show
  `0x01` from own-network clients — the classifier accepts any u8
  there now to avoid waking from operator self-search (see
  `docs/server-roundtrips.md §E.1` finding W3).
- **TCP** (`tcpproxy.go`): a bare SYN is NOT enough. The proxy holds
  the accepted client connection and reads up to `wakeMinBytes`
  (default 64) within `wakePreReadDeadline` (default 3 s) before
  firing OnInbound. Real ACC joins send a ~418-byte PSH ≤1 ms after
  the handshake — they clear the threshold. Lobby browser hover/select
  probes, scanners, and health-checkers that SYN-then-close do NOT
  wake. The buffered head is replayed verbatim to the upstream after
  Dial (see finding W2).

Both discriminators are configurable per-instance for tests
(`SetWakeThreshold` on TCPProxy, classifier behaviour fixed in code
for UDP — the anchors are tight enough that no test seam is needed).

See also: [`../acc-iptables-init/`](../acc-iptables-init/) — the
short-lived NET_ADMIN init container that installs the OUTPUT DNAT rule
into the netholder netns so accServer's outbound to Kunos lands here.
