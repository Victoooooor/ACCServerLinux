# Server round trips — ACC native + our infrastructure

Reference for every network round trip the stack participates in, both the
protocols Kunos defines and the ones we layered on top for the wake-proxy
keepalive feature. All byte-level facts here are from live captures
(2026-05-22 / 2026-05-23 recon — see `/tmp/accrecon/*.pcap` artefacts and
git history for cross-references).

## Topology

```
                       ┌──────────── Internet ────────────┐
                       │                                  │
                       │  ACC clients worldwide           │
                       │  Kunos lobby (131.153.158.178)   │
                       └────────┬─────────────────────────┘
                                │  (game ports forwarded by router)
                                │
                                ▼  enp1s0 (host public IP)
                       ┌──────────────────┐
                       │   Linux host      │
                       └────────┬─────────┘
                                │  docker0 / acc-instances bridge
                                │
   ┌───────────────────┬───────┴────────────┬─────────────────────┐
   │                   │                    │                     │
   ▼                   ▼                    ▼                     ▼
acc-controller    acc-docker-        wake-proxy-<id>          netholder-<id>
(SPA+API:8080)    socket-proxy       │ UDP/TCP forward         │   sleep ∞
                  (mediates Docker)  │ Kunos relay (kunos.go)  │   shared netns ◄────────────┐
                                     │ control-http (9091)     │                             │
                                     │ (KUNOS_RELAY_LISTEN)    │                             │
                                     │                         │   shared by:                │
                                     │                         │   - iptables-init (transient, NET_ADMIN)
                                     │                         │   - acc-instance-<id>       │
                                     │                         │     (cap_drop ALL, wine+accServer)
                                     └─────────────────────────┘                             │
```

Three classes of containers per ACC instance under keepalive (test plan §1):

| Container | Image | Lifetime | Caps | Job |
|---|---|---|---|---|
| `netholder-<id>` | `alpine:3.21` | long-lived (`sleep infinity`, restart unless-stopped) | drop ALL | owns the shared netns so the iptables rule survives instance restarts |
| `iptables-init-<id>` | `acc-iptables-init:latest` | ~50ms one-shot, autoRemove | drop ALL + add NET_ADMIN | installs ONE iptables OUTPUT DNAT rule, exits |
| `wake-proxy-<id>` | `acc-wake-proxy:latest` | long-lived | drop ALL | UDP NAT + TCP forward + Kunos TCP MITM + control-http |
| `acc-instance-<id>` | `acc-server-wine:latest` | long-lived | drop ALL | runs Wine + accServer.exe; joins netholder's netns |

Bridge: `acc-instances` (Docker user-defined bridge, `userland-proxy:false` so
kernel DNAT handles all host-publish DNAT without a userspace docker-proxy
hop). DNS embedded by Docker on the bridge resolves `wake-proxy-<id>`,
`netholder-<id>`, `acc-controller`.

## ACC native round trips

### A. Lobby TCP session (server → Kunos:909)

**Direction.** Outbound from accServer. Kunos endpoint **hardcoded** in
accServer.exe at `131.153.158.178:909` (TCP, **no TLS**). A second
endpoint `144.76.81.131:909` is also probed occasionally — known gap
in our DNAT coverage (test plan §6.1).

**Framing.** Length-prefixed messages: `[u16 LE length][payload]`. Payload
of every message starts with a 1-byte type. No checksums, no signatures
on steady-state messages. Single long-lived TCP socket per server.

**Session lifecycle (captured 2026-05-22):**

```
1. server: SYN ───►              (ephemeral src port, dst 909)
2. server: ←─── SYN-ACK
3. server: ACK ───►
4. server: ───► REGISTRATION FRAME 1 (256 bytes raw, NOT length-prefixed)
       0x12 0x24 ...               ← starts with tcpPort u16 LE
       <~250 bytes of stack-leftover-looking memory>
                                   ← stable across reboots; Kunos likely
                                     ignores all but the first 2 bytes.
5. ~1s delay.
6. server: ───► REGISTRATION FRAME 2 (length-prefixed, payload 167–169 B)
       0xa9 0x00                   ← LE length (169 here)
       0x3a 0xc8 0x07 0x00 0x00 0x00 0x06 0x00 0x00 0x00 0x00 0x44 0x01 0x2b
                                   ← 14-byte static header
       <tcpPort u32 LE> <udpPort u32 LE>
       <u16 LE serverName length> <serverName ASCII bytes>
       <u8 trackName length> <trackName ASCII bytes>
       <~50 bytes static config defaults>
       0x01 0x00 0x00 0x40 0x00    ← 5-byte marker before token
       <~63-65 base62 chars> 0x0a 0x00 <~10 base62 chars>
                                   ← ~76-byte token blob; per-boot random;
                                     CRYPTOGRAPHICALLY VALIDATED by Kunos
                                     for listing (fabrication = TCP accepted
                                     but no lobby entry — recon 2026-05-22).
7. Kunos:  ◄─── 4-byte response   `02 00 ef 00`
                                   ← static across all instances/reboots.
                                     "got your registration, ack."
8. server: ───► FRAME 3 (14 bytes raw)
       `0c 00 3a d1 07 00 00 00 06 00 00 00 00 00`
                                   ← static; "handshake complete."
9. Kunos:  ◄─── 3-byte ACK `01 00 fd`
10. server: ───► heartbeat (16 bytes raw, ~30–60s cadence on activity, may
                vary; longer when state unchanged)
       `0e 00`                     ← length=14
       `3a f2 07 00 00 00`         ← 6-byte static type+magic
       `06 00 00 00`               ← 4 bytes (config-derived; constant
                                     across our instances)
       `00 00 00 0c`               ← 4 bytes; last byte is a session/track
                                     marker, also constant in our captures.
       *** identical bytes across instances + reboots — this is what the
       *** wake-proxy replays while accServer is paused (kunos.go).
11. Kunos: ◄─── 3-byte ACK `01 00 fd`
12. (10) and (11) repeat for the connection lifetime.
```

Observed: heartbeat traffic is sparse during quiet (no players, no session
changes). Bursts on real events (`Significant change detected, updating
lobby` in accServer log).

### B. Browser-list latency probe (clients → server:udpPort)

**Direction.** Inbound UDP from any ACC client that's loading the multiplayer
server browser. **Stateless 7-byte echo.**

**Wire format:**

```
client → server  (7 bytes)
  byte 0   : 0x17                         ← probe type
  bytes 1-3: per-client nonce (random)    ← lets client correlate the reply
  byte 4   : <flag>   (observed: 0x00 from external internet clients;
                       0x01 from LAN/own-network ACC clients —
                       /tmp/accrecon/wake5.pcap 2026-05-23. Both forms
                       are pings. Treat any u8 here.)
  bytes 5-6: serverUdpPort u16 LE         ← so client confirms the right port
                                             answered (e.g. 9231 → 0f 24)

server → client  (7 bytes — verbatim echo of the same 7 bytes)
```

That is the entire round trip. **No state, no signatures, no payload mutation
needed.** Our wake-proxy classifies these in `nat.go`'s `isBrowserPingProbe`
and answers them locally — see §D.1. Until commit `e354809` the classifier
required byte 4 == 0x00 and forwarded the LAN-variant (0x01) to upstream as
gameplay, defeating idle-pause whenever the operator searched the lobby from
their own client.

Captured at peak from ~10 different worldwide source IPs in a 10-second
window for the listed `Self host nest docker` server.

### C. Player connect / gameplay (clients → server)

**Direction.** Inbound, multi-protocol.

1. **TCP 3-way handshake to `tcpPort` (default 9232).**
   ```
   client SYN ───►        Flags [S]
            ◄─── SYN-ACK  Flags [S.]
   client ACK ───►        Flags [.]
   ```
2. **Application handshake on the TCP socket** — single P[USH] packet ~400+
   bytes. Payload includes:
   - Steam-signed game-server-login token / SteamID64 (visible as ASCII
     digits in the hex).
   - Player name and ACC version.
3. **Kunos validation** (server-side, internal). On accept, server starts
   exchanging gameplay traffic with the player via **UDP `udpPort`** (default
   9231) in length-variable frames (observed 11/13/18/68 byte payloads).
4. Throughout the session, accServer also pushes "lobby update" frames on
   the TCP session to Kunos (see §A.10 — the same `0e 00 3af2…` heartbeat
   shape).

Wake heuristic on the TCP path (updated 2026-05-23, commit `09106ec`):
a bare TCP SYN is NOT enough to wake the server. The wake-proxy
holds the accepted client connection and reads up to `wakeMinBytes`
(default 64) within `wakePreReadDeadline` (default 3 s) before firing
OnInbound. ACC's join PSH (step 2) is ~400+ bytes and clears the
threshold within ~1 ms of the TCP handshake completing — real joins
wake; SYN-only/short-close probes from the ACC lobby hover/select UX,
scanners, and load-balancer health checks do not. The buffered head is
replayed to the upstream verbatim after the controller unpauses, so
the player sees a normal join from their perspective.

## D. Our infrastructure round trips

### D.1 Inbound UDP — browser-ping echo at the wake-proxy

`udp-wake-proxy/nat.go::readLoop`

```
external client (199.x:rand)
   │
   ▼  UDP, dst host:9231
host iptables (router port-fwd already done outside) → bridge → veth → wake-proxy
   │
   ▼ ReadFromUDP
isBrowserPingProbe(pkt, listenPort 9231) ?
   ├── true  → WriteToUDP(pkt, client) ; NO OnInbound ; NO upstream flow
   └── false → OnInbound() (wake decision) + forward(client, pkt) to netholder netns
```

Echo round trip measured live: **<100 µs** sender → host → echo → sender.
`isBrowserPingProbe` is bound to `listenPort` extracted at `Start()` time
from the actual bound socket (handles `:0` test cases).

### D.2 Inbound UDP — gameplay forwarding

For non-probe UDP, the wake-proxy maintains a **per-source-port flow table**
keyed by `(srcIP, srcPort)`. First datagram for a key opens a new
`net.Dial("udp", "netholder-<id>:9231")` upstream conn lazily (re-resolves
Docker DNS each time so a netholder restart picks up a new bridge IP).
Capped at 4096 concurrent flows (`maxFlows`). Reaper evicts entries idle
longer than `PROXY_FLOW_IDLE` (default 120s).

```
   client                  wake-proxy                       netholder netns
                                                            (accServer listens)
client → :9231 ──────────► readLoop
                              │
                              ▼ forward()
                          (per-flow upstream) ──UDP──► :9231 ──► accServer
                                                                     │
                              ▼ upstreamLoop ◄────────UDP────────────┘
                              │
client ◄── WriteToUDP ────────┘
```

### D.3 Inbound TCP — game-channel forwarding + wake

`udp-wake-proxy/tcpproxy.go`. New TCP connection to `:9232` accept →
`OnInbound()` (wake decision) → `net.Dial("tcp", "netholder-<id>:9232")` →
io.Copy in both directions.

### D.4 Outbound TCP — Kunos relay (MITM keepalive)

`udp-wake-proxy/kunos.go`. Hub of the keepalive feature.

```
accServer (in netholder netns)
   │
   ▼ syscall: connect("131.153.158.178:909")
netholder's iptables nat OUTPUT chain
   │ rule (installed by acc-iptables-init at create time):
   │    -A OUTPUT -d 131.153.158.178/32 -p tcp --dport 909
   │       -j DNAT --to-destination <wake-proxy-bridge-ip>:9090
   ▼
wake-proxy:9090 (kunos.go ::Start)
   │
   ▼ on accept(): net.Dial("tcp", "131.153.158.178:909")
                  SetKeepAlive(true), SetKeepAlivePeriod(30s)
   │
   ▼
Kunos:909 (real lobby)

Bidirectional pump while accServer is running:
   ┌─ accServer ──client--► copyClientToUpstream ──upstream---► Kunos
   └─ accServer ◄---client─ copyUpstreamToClient ◄---upstream── Kunos
              (upWriteMu serialises writes to the upstream socket)
```

**On Pause** (autonomous or controller-driven — see §D.5/D.6):

- `KunosRelay.Pause()` starts a `heartbeatLoop` goroutine.
- Every `keepInterval` (default 30s, env `KUNOS_HEARTBEAT_INTERVAL`):
  - Acquire `upWriteMu`.
  - Set 5s write deadline.
  - `upstream.Write(staticHeartbeat)` (the 16 bytes from §A.10).
  - Release lock.
- `copyUpstreamToClient` **drops** bytes received from Kunos during pause
  (those are acks for our own heartbeats — accServer didn't send them and
  would not expect their acks on wake).

**On Wake**:

- `KunosRelay.Wake()` flips the `paused` flag. The heartbeat goroutine
  observes `!paused` on its next tick (≤ keepInterval) and returns.
- `copyUpstreamToClient` resumes forwarding.
- accServer's existing TCP socket continues — **Kunos never saw a close**.

### D.5 Wake-proxy → controller — autonomous idle pause/wake callbacks

`udp-wake-proxy/control.go::loop` (idle detect) + `OnInbound` (wake detect).

```
On idle  (no qualifying inbound for PROXY_IDLE_TIMEOUT seconds):
   1. control.go's loop fires:
        Control.paused = true
        go post(pauseURL)         ─────HTTP POST X-Lazytainer-Token───►  controller
                                                                              │
   2. controller:                                                             │
        /api/internal/instances/<id>/pause                                    │
        verify X-Lazytainer-Token matches DB.internal_token                   │
        docker pause <containerId>                                            │
        DB row.status = paused                                                │
   3. control.go (right after post returns):                                  │
        relay.Pause()  ──────────►  heartbeatLoop starts                      │
                                                                              ▼

On first non-ping inbound:
   1. control.go OnInbound:
        Control.paused = false
        relay.Wake()              ─────────► heartbeatLoop exits at next tick
        go post(wakeURL)          ─────HTTP POST X-Lazytainer-Token───►  controller
                                                                              │
   2. controller:                                                             │
        /api/internal/instances/<id>/wake                                     │
        token check                                                           │
        docker unpause                                                        │
        DB row.status = running                                               ▼
```

### D.6 Controller → wake-proxy — UI-button pause/wake (control HTTP)

`udp-wake-proxy/control_http.go` (NEW in commit `023bd14`).

```
UI button click "Pause"
   │
   ▼  HTTPS through Cloudflare Tunnel → reverse proxy → controller
controller HTTP /api/instances/<id>/pause
   │
   ▼  InstanceService::pause()
docker pause <containerId>
DB row.status = paused
   │
   ▼  notifyWakeProxyControl(id, internal_token, "pause")
HTTP POST  http://wake-proxy-<id>:9091/pause
           Header: X-Lazytainer-Token: <internal_token>
   │
   ▼  wake-proxy control_http.go gated()
verify token (constant-time compare via crypto/subtle)
Control.ForcePause()  →  Control.paused = true ; relay.Pause()
   │
   ▼ 200 OK back to controller
   │
controller co_return  (pause API responds 200 to UI)

Symmetric for /wake → ForceWake().
```

**Token model.** Single per-instance 256-bit random hex string lives in the
DB column `instances.internal_token` and in the sidecar's env
(`LAZYTAINER_CALLBACK_TOKEN`). Used for **both directions** of the
controller↔sidecar bridge:
- wake-proxy → controller (autonomous idle callbacks, §D.5)
- controller → wake-proxy (UI pause/wake, §D.6)

Same shared value; we just trust it symmetrically. Constant-time compare
on both sides.

### D.7 SPA → controller — log streaming

WebSocket `wss://accadmin.victooor.com/ws/instance/<id>/logs`. Backend at
`controller/src/ws/`:

- `LogTailer` polls `GET /v1.43/containers/<id>/logs?since=<unix-sec>&timestamps=1`
  every 2s via the socket-proxy. Drogon's HttpClient buffers the whole body
  (known limitation — see `kunos-lobby-protocol-spoof-untenable-keepalive-works`
  memory and the polling-tailer commit `79577d2`).
- Parses RFC3339Nano timestamps off each line. Dedupes overlap by precise
  ts (since-cursor has only whole-second resolution).
- Recognised lines → typed `LogEvent` variant.
- Published into a per-instance ring-buffer `InstanceEventBus` along with
  the source `tsMs` (commit `e08fc79` — events carry their real Docker
  timestamp, not the wall-clock when re-streamed).
- WS controller fans events out + supports backfill on subscribe.

## E. Failure / edge round trips

| Scenario | Network behaviour | Wake-proxy response |
|---|---|---|
| Kunos drops upstream TCP (network blip) | wake-proxy's `copyUpstreamToClient` sees EOF | accServer sees a TCP close, will re-dial → DNAT rule still in place → new connection through wake-proxy → fresh handshake with Kunos |
| Netholder restart (`unless-stopped` brings it back) | New netns → DNAT rule is GONE | **Auto-recovered.** `wiring::NetholderRecovery` polls every 15 s (default), detects netholder StartedAt changes, and re-runs `acc-iptables-init` for the affected instance. setup.sh's `iptables -C` check makes the install idempotent so spurious re-runs are no-ops. See `wiring/netholder_recovery.{hpp,cpp}`. |
| Wake-proxy restart | KUNOS_RELAY_LISTEN re-bound; iptables rule unchanged; accServer's TCP socket drops | accServer re-dials → DNAT → fresh relay session |
| accServer crash | Container exits | Restart policy (none on instance) → operator action via UI |
| Multi-IP Kunos (`144.76.81.131:909`) | accServer dials a different IP not covered by our DNAT | Bypasses the relay (test plan §6.1). Heartbeat keepalive won't sustain that secondary session if Kunos uses it. Open follow-up. |
| acc-iptables-init image missing | Init container can't start | Controller's create() rollback: undo netholder, sidecar, config dir; no orphan state (verified §4.4) |

## E.1 Wake-defeating hazards (live regressions surfaced 2026-05-23)

Three independent paths could quietly defeat `docker pause` even when the
external traffic looked correctly filtered. All three are fixed; this
ledger keeps the next operator from re-discovering them.

| ID | Trigger | Mechanism | Fix (commit) |
|---|---|---|---|
| W1 | Docker HEALTHCHECK on the game container | Docker 29 + cgroup-v2 implicitly unfreezes the freezer cgroup to run the healthcheck's `docker exec`, every 30 s. Container cycles paused → running every interval; no controller audit (the daemon does it). | Controller spec now emits `Config.Healthcheck = {"Test": ["NONE"]}` for every spawned game container (`b6c6f43`). Image keeps its HEALTHCHECK for standalone use. |
| W2 | Bare TCP SYN to game port from a non-join source | `tcpproxy.go` called `OnInbound` on every accept. Lobby browser hover/select / scanners / health probes connected, sent nothing, closed — yet woke the server. | `tcpproxy.go` now requires the client to push ≥ `wakeMinBytes` (default 64) within `wakePreReadDeadline` (default 3 s) before firing OnInbound. Buffered head is replayed to the upstream after wake (`09106ec`). |
| W3 | LAN-client 7-byte browser probe with `byte[4] = 0x01` | Original recon captured byte 4 as `0x00` from external internet clients. LAN/own-client variant uses `0x01`. The strict classifier rejected the variant, forwarded to upstream as gameplay, fired OnInbound, woke the server. | `isBrowserPingProbe` no longer checks byte 4; the remaining anchors (len 7, byte 0 = 0x17, bytes 5-6 = listenPort LE) discriminate from real gameplay (`e354809`). |

## F. Port reference (host-visible)

| Port | Direction | What |
|---|---|---|
| `udp/9231–9430` | inbound from internet via router port-forward | game UDP ports for ACC instances (one pair per instance starting from `basePort`) |
| `tcp/9232–9430` | inbound from internet | game TCP ports (paired with the udp above) |
| `tcp/39425` (configurable) | loopback ONLY | controller HTTP listener; reverse-proxied via Cloudflare Tunnel for external admin access |
| Docker internal | bridge-only | socket-proxy `:2375`, wake-proxy `:9090` (kunos relay listener), wake-proxy `:9091` (control-http) — never published on the host |

## See also

- `docs/test-plan-lobby-keepalive.md` — test cases for all of the above.
- `docs/audit-security-selfhosted.md` — security model + cap posture
  rationale.
- `docs/design-instance-bridge-wake-proxy.md` — original de-host-net design.
- `acc-iptables-init/README.md` — netholder-pattern rationale.
- `udp-wake-proxy/kunos.go` — the relay implementation; doc-comment matches §D.4.
- `udp-wake-proxy/control_http.go` — the controller-driven side; matches §D.6.
