# Design — De-host-net the ACC instances: bridge + UDP wake-proxy sidecar

**Date:** 2026-05-22
**Status:** **implemented** (merged via PR #1 `1975022` Feat/bridged instances
wake-proxy, plus follow-on `55e4d56` / `ca1234c` / `ee76da1` / `6ebcd39` /
`5941d69` / `f64538f` / `023bd14` for the Kunos lobby-keepalive overlay).
**Supersedes:** the C1 host-firewall remediation that had been merged in
`b1cf3c2` (`scripts/harden-host.sh` iptables uid-rule, since deleted) and
reverses `architecture.md` locked decision #2 (`--network=host` for
instances).

---

## 1. Problem

The Critical finding **C1** (`docs/audit-security-selfhosted.md`) exists only
because ACC instance containers run `--network=host`. Host networking lets a
compromised game container (closed-source `accServer.exe`, Wine, public-UDP
attack surface) reach the Docker socket-proxy on `127.0.0.1:2375` and
`containers/create` its way to host root. The merged fix papers over it with a
host iptables uid-rule (`harden-host.sh`) — an **imperative host script**.

**Goal (operator's):** harden via **Docker config alone** — no host script —
while keeping the two things host-net bought:
1. Low UDP latency for the racing sim.
2. **Wake-on-packet** (a paused server auto-resumes when a player connects).

## 2. Decision

Drop `--network=host` for instances. Specifically:

- **ACC instances run on a bridge network** with published game ports
  (`-p <udp>:<udp>/udp -p <tcp>:<tcp>/tcp`). Network isolation returns →
  the game container can no longer reach the socket-proxy → **C1 closed by
  Docker, no firewall needed.**
- **`userland-proxy: false`** in `/etc/docker/daemon.json` → published ports use
  kernel DNAT instead of the userspace `docker-proxy` hop.
- **A per-instance UDP wake-proxy sidecar** replaces the lazytainer sidecar.
  It owns the published port, forwards UDP to the (bridged) instance, triggers
  wake on inbound traffic, and reports activity for idle-pause.
- **socket-proxy is no longer published on `127.0.0.1:2375`** — it becomes
  internal-only on `controller-net`. Only the controller (bridge DNS) reaches
  it. The new sidecar needs **no** Docker access at all (see §4).
- **`scripts/harden-host.sh` is deleted.** Remaining host config is declarative
  `daemon.json` (`userland-proxy:false`, json-file log caps), not a script.

### Why not the fancier alternatives
- **ipvlan/macvlan** (native latency + real client IP): only worth it if ACC
  needed the client IP. It does **not** — ACC bans/identifies strictly by
  **SteamID64** (`cfg/blacklist.txt`, `/ban_id`), never by IP, and runs behind
  NAT routinely. So a relay masking the client IP is harmless. ipvlan would add
  IP-management + host↔container quirks for no benefit here.
- **eBPF/XDP wake trigger** (no data-path proxy, native steady-state): real
  power, but real eBPF complexity + a privileged loader. Justified only to shave
  the relay's ~10µs — which the measurements (below) show is negligible. YAGNI.

## 3. Latency evidence (measured 2026-05-22, real Docker netns, loopback)

µs, 0% loss. "no proxy" = bench against the container bridge IP (bypasses
`docker-proxy`), i.e. equivalent to `userland-proxy:false`+DNAT.

| Path | RTT p50 | RTT p99 | load p50 | load p99 | load jitter |
|---|--|--|--|--|--|
| host-net (today) | 8.9 | 12.8 | 58 | 152 | 100 |
| bridge, no proxy | 7.2 | 11.7 | 71 | 153 | 33 |
| bridge + docker-proxy (default) | 21.3 | 36.3 | 277 | 535 | 110 |
| **bridge + relay, no proxy** (proposed) | 17.6 | 36.3 | 130 | 311 | 67 |

- Bridging with `userland-proxy:false` ≈ host-net (the tax is `docker-proxy`).
- Relay adds ~10µs idle / ≤~70µs under a synthetic 30-thread loopback storm;
  worst-case p99 ≤0.3ms vs 10–60ms player WAN RTT (<1%). Acceptable.
- Harness: `/tmp/udp-latency-bench/bench.c` (echo / epoll relay / threaded
  latency client). Loaded column is bench-side contention (one host, 30
  ping-pong threads) → conservative; real independent players jitter less.

## 4. Architecture

```
                         Host
  player ──UDP HostIP:9231/udp──┐
                                ▼  (kernel DNAT, userland-proxy:false)
                    ┌───────────────────────────┐   controller-net (bridge)
                    │ wake-proxy sidecar         │   ┌──────────────────────┐
                    │  - owns published port     │   │ controller (always-on)│
                    │  - UDP NAT → instance      │──▶│  - docker client via  │
                    │  - on inbound-while-idle:  │   │    socket-proxy (DNS) │
                    │    POST controller /wake   │──▶│  - pause/unpause inst │
                    │  - reports last-activity   │   │  - owns instance↔proxy│
                    └─────────────┬─────────────┘   │    mapping (DB)       │
                                  │ UDP (bridge)     └──────────┬───────────┘
                                  ▼                              │ (internal only)
                    ┌───────────────────────────┐    ┌──────────▼───────────┐
                    │ acc-instance (bridged)     │    │ docker-socket-proxy  │
                    │  accServer.exe under Wine  │    │  (NOT host-published) │
                    │  capDrop ALL, no-new-priv  │    └──────────────────────┘
                    │  CANNOT reach the proxy ◀──────── C1 closed
                    └───────────────────────────┘
```

### Components
- **acc-instance** — bridged, published game ports, existing hardening
  (capDrop ALL, no-new-privileges, mem/cpu/pids limits, gated read-only rootfs).
  No host-net. Cannot reach `socket-proxy`.
- **wake-proxy sidecar** (new, replaces lazytainer-fork) — bridged, joins the
  instance network, publishes the game ports, forwards UDP to the instance.
  **No Docker access.** Drops to non-root + capDrop ALL + no-new-privileges +
  read-only rootfs (it only needs sockets). Small static Go or C binary.
- **controller** — unchanged trust position; reaches `socket-proxy` by bridge
  DNS; performs pause/unpause; holds instance↔proxy mapping; exposes the
  existing token-gated `/api/internal/instances/{id}/wake|pause`.
- **socket-proxy** — internal-only (drop the `127.0.0.1:2375` ports stanza).

### Wake / pause flow
- **Forwarding:** sidecar is a UDP NAT — per-client `(srcIP,srcPort)` → upstream
  socket to `instanceIP:port`; conntrack + the sidecar's flow table carry the
  round trip (see audit doc / discussion). Idle flows evicted on timeout.
- **Wake:** on inbound packets while the instance is paused, the sidecar POSTs
  the token-gated wake callback (debounced). Controller `docker unpause`s. The
  first packet(s) during the freeze are lost; the ACC client retransmits its
  handshake (TODO §7 verify) and connects once live — same semantics as
  lazytainer + `docker pause` today.
- **Pause:** sidecar reports `last-activity`; controller idle logic (existing
  player-count/idle design) pauses after the configured timeout. (Removes
  lazytainer's pcap traffic detection — the proxy *is* the traffic signal.)

## 5. Code changes

| Area | Change |
|---|---|
| `controller/src/api/instances/service.cpp` `buildAccContainerSpec` | `networkMode` → bridge net (e.g. `acc-instances`); add real `portBindings` (DTO+serializer already support both). Drop host-net. |
| `controller/src/lazytainer/` → rename to `proxy/` (or new) | `SidecarManager` spawns the **wake-proxy** image instead of lazytainer; passes instance IP/ports + callback URL/token; no Docker-host env. |
| new `udp-wake-proxy/` | new minimal sidecar image (UDP NAT + debounced wake callback + activity report + idle eviction). Replaces `lazytainer-fork/`. |
| `docker/compose.yml` | remove socket-proxy `127.0.0.1:2375` ports stanza (internal-only); define the `acc-instances` bridge if used; keep existing cap/limit/read_only hardening. |
| `/etc/docker/daemon.json` (operator/docs) | `{"userland-proxy": false, "log-driver":"json-file","log-opts":{"max-size":"10m","max-file":"3"}}`. Documented, not scripted. |
| `scripts/harden-host.sh` | **delete**; drop the reference from `install-acc-server.sh`. |
| `docs/architecture.md` | reverse locked decision #2; document bridge + wake-proxy + `userland-proxy:false`. |
| `docs/audit-security-selfhosted.md` §C1 | update: fixed by de-host-net (not firewall); note residual = none for the game container. |
| tests | service spec (bridge + portBindings), proxy sidecar spec, wake/pause flow, UDP NAT unit tests for the new proxy. |

## 6. Security outcome
- **C1 closed at the root** — game container is network-isolated; cannot reach
  the socket-proxy. No uid-firewall, no `userns-remap` needed *for C1*.
- **socket-proxy** reachable only by the controller (internal bridge) — minimal
  surface. The new sidecar holds no Docker access (lazytainer did).
- **All hardening is Docker/daemon config** — no imperative host script.
- H1/H2/H4/M1/M3/M5 (limits, caps, read-only, log caps) carry over unchanged to
  the bridged instance + the new sidecar.

## 7. Risks / open items
1. **`userland-proxy:false` UDP on Docker 29** — historically a moby caveat
   (libnetwork#2423). One-time flip-test (`daemon.json` + restart) + a real
   non-loopback UDP check, or rely on `smoke-test.sh`. **Must verify before ship.**
2. **ACC client retransmit on first-packet-loss during wake** — assumed (game
   clients retry connection); verify against a real client, else add a short
   pre-warm or have the sidecar buffer the first datagrams across unpause.
3. **Sidecar UDP-NAT correctness at scale** — per-flow eviction tuning; many
   players per instance (bench proven to 30 @ 0% loss; validate higher).
4. **Wake latency** — `docker unpause` is ~ms; confirm within ACC's connect
   retry window.
5. **macvlan/ipvlan revisit** only if a future need for real client IP appears.

## 8. Build sequence (TDD)
1. Add bridge `networkMode` + `portBindings` to `buildAccContainerSpec` (+tests).
2. Build the `udp-wake-proxy` image: UDP NAT relay + wake callback + activity
   report + idle eviction (+unit tests; reuse the spike relay as the core).
3. `SidecarManager` → spawn wake-proxy (drop lazytainer/Docker-host) (+tests).
4. Controller pause/wake wiring to the proxy callback; idle-pause via activity
   report (+tests).
5. compose: socket-proxy internal-only; `acc-instances` net; `daemon.json` docs.
6. Delete `harden-host.sh` + `lazytainer-fork/`; update `architecture.md`,
   `audit-security-selfhosted.md`, `install-acc-server.sh`.
7. `userland-proxy:false` flip-test + `smoke-test.sh` end-to-end.
