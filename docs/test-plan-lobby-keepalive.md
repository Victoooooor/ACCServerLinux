# Test plan — lobby-session keepalive

Coverage for the Kunos lobby-keepalive feature added across commits
`55e4d56`, `ca1234c`, `ee76da1`, `6ebcd39`, `5941d69`, `f64538f`. Goal: a
paused ACC server stays listed in the in-game lobby until a real player
sends traffic, at which point it wakes within seconds.

## In scope

* Wake-proxy Go relay (`udp-wake-proxy/kunos.go`) + browser-ping echo
  classifier (`udp-wake-proxy/nat.go`).
* `acc-iptables-init` one-shot image.
* Controller orchestration of netholder + iptables-init + game container.
* Sidecar `PROXY_UPSTREAM_HOST` override under keepalive.
* Feature flag plumbing (`CONTROLLER_LOBBY_KEEPALIVE_ENABLED`).

## Out of scope

* Drogon HTTP client tuning. Unchanged.
* WS log streaming. Covered by separate plan.
* Reconciler behaviour. Unchanged.
* Multi-IP Kunos coverage (known gap; filed as follow-up).

## Environment requirements

* Linux host with Docker 24+ (cap_add NET_ADMIN, network=container:other,
  share-netns supported).
* `acc-instances` Docker network present (compose brings it up).
* `acc-iptables-init:latest` image built locally (`cd acc-iptables-init &&
  docker build -t acc-iptables-init:latest .`).
* `acc-wake-proxy:latest` rebuilt after any `kunos.go`/`nat.go` change.
* Outbound TCP to `131.153.158.178:909` reachable from the host (for live
  Kunos tests only).
* Valid ACC server binary at `$ACC_BINARY_HOST_PATH` for any test that
  exercises Wine.

---

## 1. Unit tests (must always pass; gate every commit)

### 1.1 Wake-proxy Go (`udp-wake-proxy/`)

| Test | File | Asserts |
|---|---|---|
| `TestNATRoundTrip` | `nat_test.go` | Basic UDP NAT round-trip preserves bytes per flow. |
| `TestNATEviction` | `nat_test.go` | Idle flows evicted after `idle` window. |
| `TestNATBrowserPingEchoedLocallyNotForwarded` | `nat_test.go` | Browser probes (`0x17 …00 <port LE>`) echoed locally; no upstream flow, no OnInbound. |
| `TestNATNonProbeStillWakesAndForwards` | `nat_test.go` | Non-probe UDP still triggers OnInbound + forwards. |
| `TestKunosRelayTransparentForward` | `kunos_test.go` | Bidirectional byte pump when not paused. |
| `TestKunosRelayHeartbeatWhilePaused` | `kunos_test.go` | After `Pause()`, static 16-byte heartbeat hits upstream on tick. Upstream→client bytes silently dropped. |
| `TestKunosRelayWakeResumesForwarding` | `kunos_test.go` | After `Wake()`, forwarding resumes. |
| `TestKunosRelayPauseBeforeClientIsNoop` | `kunos_test.go` | `Pause()` before any client connects = no panic, no bytes sent. |
| `TestKunosRelayStopShutsDownCleanly` | `kunos_test.go` | `Stop()` closes listener + upstream + waits goroutines. |
| `TestKunosRelayPreservesArbitraryBytes` | `kunos_test.go` | 1KB random payload preserved. |
| `TestControlWakeDebounceAndPause` | `control_test.go` | Idle → relay.Pause() lockstep; first packet → relay.Wake() lockstep. |
| `TestTCPProxy` | `control_test.go` | TCP relay basic. |

Command:
```sh
cd udp-wake-proxy && go test -race -timeout 60s ./...
```
**Pass criterion:** all green, race-clean.

### 1.2 Controller C++ (`controller/`)

Net-new for the feature:

| Test | File | Asserts |
|---|---|---|
| `InstanceServiceFreeHelpers.BuildNetholderSpec_*` (3) | `service_test.cpp` | netholder name/network/cmd/hardened-posture/restart-policy. |
| `InstanceServiceFreeHelpers.BuildIptablesInitSpec_*` (4) | `service_test.cpp` | init spec network mode, cap posture, env passthrough, autoRemove. |
| `InstanceServiceTest.CreateWithLobbyKeepaliveSpawnsNetholderAndInitInCorrectOrder` | `service_test.cpp` | Ordering, `upstreamHost=netholder-<id>`, networkMode=container:netholder-<sha>, `cap_drop ALL` preserved on game container. |
| `InstanceServiceTest.CreateWithLobbyKeepaliveDisabled_SkipsNetholderEntirely` | `service_test.cpp` | OFF path: no netholder, no init, plain bridge networkMode. |
| `InstanceServiceTest.CreateRollsBackOnDockerCreateFailure` | `service_test.cpp` | New order: sidecar spawned + destroyed on failure. |
| `InstanceServiceTest.CreateRollsBackOnSidecarSpawnFailure` | `service_test.cpp` | No game container created if sidecar fails; config dir cleaned. |

Command:
```sh
cd controller && ctest --test-dir build
```
**Pass criterion:** all 292+ green.

---

## 2. Container-level smoke (real Docker, no controller)

These exercise the iptables-init image in isolation. No ACC running.

### 2.1 Init container installs the rule (idempotent)

**Steps:**
1. `docker network create acc-instances` (if absent).
2. `docker run -d --name netholder-demo --network acc-instances alpine:3.21 sleep infinity`
3. `docker run -d --name mock-wp --network acc-instances alpine:3.21 sleep infinity`
4. `docker run --rm --network=container:netholder-demo --cap-add NET_ADMIN -e WAKE_PROXY_HOST=mock-wp acc-iptables-init:latest`
5. Inspect: `docker run --rm --network=container:netholder-demo --cap-add NET_ADMIN alpine:3.21 sh -c 'apk add -q iptables && iptables -t nat -S OUTPUT'`

**Expected:** exit 0; line `-A OUTPUT -d 131.153.158.178/32 -p tcp --dport 909 -j DNAT --to-destination <mock-wp-ip>:9090` present.

**Idempotency:** re-run step 4. Expect log `iptables-init: rule already present` and rule count still 1.

### 2.2 Failure: unresolvable WAKE_PROXY_HOST

**Steps:** run init with `WAKE_PROXY_HOST=nonexistent-xyz123`.
**Expected:** non-zero exit; stderr says "failed to resolve … after 5 attempts".
**Why test:** controller-side rollback depends on detecting init failure.

### 2.3 Required env missing

**Steps:** run init with no `WAKE_PROXY_HOST` env.
**Expected:** non-zero exit; stderr says "WAKE_PROXY_HOST is required".

---

## 3. Service-level (controller + fakes, no live ACC)

Driven by `ctest` already (§1.2). No additional scripts.

Specifically verifies (via FakeDockerClient call ordering):
* Create-keepalive sequence: netholder-create, netholder-start, sidecar-spawn, init-create, init-start, init-inspect (polled), game-create.
* Remove flow attempts `removeContainer("netholder-<id>")` and tolerates `DockerNotFound`.

---

## 4. End-to-end (live Docker + live Kunos lobby)

Requires real ACC binary + outbound to Kunos. Manual / scripted, ~10 min.

### 4.1 Happy path — keepalive ON, autonomous idle, listing sustained

**Pre:** `CONTROLLER_LOBBY_KEEPALIVE_ENABLED=true`, controller restarted with the flag visible in `docker exec acc-controller printenv`.

**Steps:**
1. Create instance via API with `idleTimeoutSeconds: 60`.
2. Start instance.
3. `docker ps -a` — expect `netholder-<id>`, `wake-proxy-<id>`, `acc-instance-<id>` all running; no `iptables-init-<id>` (autoRemove).
4. Inspect netholder's netns iptables nat OUTPUT — DNAT rule present pointing at wake-proxy IP `:9090`.
5. Inspect game container — `HostConfig.NetworkMode = container:<netholder-sha>`, `CapAdd` empty, `CapDrop = [ALL]`.
6. Inspect sidecar env — `PROXY_UPSTREAM_HOST=netholder-<id>`, `KUNOS_RELAY_LISTEN=0.0.0.0:9090`.
7. Conntrack: see `src=<netholder-ip> dst=<wake-proxy-ip> sport=… dport=9090 ESTABLISHED` AND `src=<wake-proxy-ip> dst=131.153.158.178 dport=909 ESTABLISHED`.
8. Wake-proxy log includes `kunos-relay 0.0.0.0:9090 -> 131.153.158.178:909 (heartbeat 30s)`.
9. Wait `idleTimeoutSeconds + 30s`. Instance flips to `paused=true` via wake-proxy's autonomous idle.
10. `tcpdump` host for `src host <host-public-IP> and dst host 131.153.158.178 and dst port 909` for ~2 min. Expect: ~4 length-16 frames at ~30s cadence, each with payload exactly `0e 00 3a f2 07 00 00 00 06 00 00 00 00 00 00 0c`.
11. Each heartbeat ACK'd by Kunos with a length-3 inbound frame `01 00 fd`.
12. Upstream TCP stays ESTABLISHED in conntrack throughout.
13. Verify lobby presence: from a host on a **different public IP** (mobile hotspot, friend), find the server in the in-game browser by name. (Same-IP suppression / cache effects make this unreliable from the LAN.)

**Pass:** all of (3)–(12). (13) confirmed at least once before declaring shippable.

### 4.2 Wake on real player join

**Pre:** instance paused per §4.1.

**Steps:**
1. From another network, click the server in the in-game browser, hit Join (or `nc -u <public-ip> <udp-port>` with a non-7-byte payload).
2. Within ~1s wake-proxy's `OnInbound` fires.
3. Wake-proxy POSTs `/wake` to controller; controller unpauses container.
4. Wake-proxy relay's heartbeat goroutine exits at next tick (≤30s) and forwarding resumes.
5. accServer's existing TCP socket to Kunos unblocks; player completes the connect handshake.

**Pass:** instance goes `paused=false`; conntrack still shows the SAME upstream TCP `ESTABLISHED` (same source port — no reconnect); player able to enter the session.

### 4.3 Negative — keepalive OFF preserves classic behaviour

**Pre:** `CONTROLLER_LOBBY_KEEPALIVE_ENABLED=false` (default).

**Steps:**
1. Create + start instance.
2. `docker ps -a` — expect `wake-proxy-<id>` and `acc-instance-<id>` only. **No netholder. No iptables-init.**
3. Inspect game container `NetworkMode = acc-instances`.
4. Sidecar env: `PROXY_UPSTREAM_HOST=acc-instance-<id>` (NOT netholder).
5. No iptables OUTPUT DNAT rule for 131.153.158.178 in any container's netns.

**Pass:** all of (2)–(5).

### 4.4 Negative — init failure rolls back the instance

**Pre:** keepalive ON, but `acc-iptables-init:latest` image not present locally.

**Steps:**
1. `docker rmi acc-iptables-init:latest`.
2. Create instance.
3. Create call returns 5xx; error mentions "iptables-init" or createContainer failure.
4. `docker ps -a` — no leftover netholder, no leftover sidecar, no game container with this instance's id.
5. Config dir `/srv/acc/cfg/<id>` gone.
6. DB row absent.

**Pass:** complete rollback — no orphans.

### 4.5 Negative — netholder dies mid-life

**Pre:** instance running with keepalive.

**Steps:**
1. `docker kill netholder-<id>`.
2. Restart policy `unless-stopped` brings it back.
3. Iptables rule is GONE from the new netns (netns recreated on restart).

**Expected outcome (documented limitation, NOT a passing case yet):**
Heartbeats break and Kunos drops the listing. Re-running the init container
restores it. **This is not currently automated** — file as follow-up.

### 4.6 Multi-instance isolation

**Pre:** keepalive ON.

**Steps:**
1. Create 3 instances back-to-back; start all.
2. Each gets its own netholder + sidecar + game container.
3. Each netholder's netns has its OWN iptables rule pointing at its OWN sidecar (different wake-proxy IPs).
4. Pause instance A. Verify instances B and C unaffected (their sidecars still forwarding, their Kunos sessions intact).
5. Remove instance B. Verify only B's netholder + sidecar + game container removed; A and C untouched.

**Pass:** no cross-instance interference at any step.

---

## 5. Regression — existing functionality unchanged with flag OFF

Default `CONTROLLER_LOBBY_KEEPALIVE_ENABLED=false`. Re-run the full pre-existing smoke:

```sh
bash scripts/smoke-test.sh
```

**Pass:** 15/15 steps as before. **Failure here is a release blocker.**

---

## 6. Known gaps (file as follow-ups; not pass-criterion blockers)

1. **Multi-IP Kunos.** accServer additionally targets `144.76.81.131:909`.
   Current DNAT rule only matches `131.153.158.178`. Fix: enumerate the
   pool, install one rule per IP (or use a coarser match).

### Resolved

* **~~Netholder restart loses iptables rule~~** (fixed by
  `wiring::NetholderRecovery`). Long-running poller in the controller
  detects netholder StartedAt changes every 15 s (default) and
  re-runs `acc-iptables-init` for the affected instance. setup.sh's
  `iptables -C` check makes the install idempotent. Unit tests in
  `tests/wiring/netholder_recovery_test.cpp`.


* **~~Controller-initiated pause~~** (fixed in commit `023bd14`). The
  controller's `pause()` / `wake()` now POST to the wake-proxy's
  token-gated control-http endpoint at `:9091`, which calls
  `Control.ForcePause()` / `ForceWake()` → `relay.Pause()` /
  `relay.Wake()`. UI-initiated pauses now engage the heartbeat
  keepalive identically to the wake-proxy's autonomous idle path. See
  [`server-roundtrips.md §D.6`](server-roundtrips.md).
* **~~Image HEALTHCHECK defeats pause (W1)~~** (fixed in `b6c6f43`).
  Docker 29 + cgroup-v2 unfreezes the freezer cgroup to run the
  acc-server-wine HEALTHCHECK every 30 s, cycling pause/unpause with no
  controller audit trail. Controller spec now emits `Healthcheck.Test=
  ["NONE"]` on every spawned game container.
* **~~Bare TCP SYN wakes from non-join probes (W2)~~** (fixed in
  `09106ec`). `tcpproxy.go` now requires the client to push at least 64
  bytes within 3 s before firing OnInbound; the buffered head is
  replayed to the upstream after wake. Lobby browser hover/select,
  scanners, and health probes that SYN-then-close no longer wake.
* **~~LAN browser-ping variant slips classifier (W3)~~** (fixed in
  `e354809`). The 7-byte UDP probe from LAN/own-network clients carries
  byte 4 = `0x01` (vs `0x00` from external clients captured during
  original recon). Classifier no longer checks byte 4 — len-7 + magic
  `0x17` + port LE at bytes 5-6 is enough to discriminate from any
  plausible gameplay datagram.

### New test cases (regression gates for the W1/W2/W3 fixes)

* **W1 regression.** Create instance with keepalive on. Pause via UI.
  Wait ≥ 90 s (3 × HEALTHCHECK interval). Inspect `docker events`:
  expect ZERO `unpause` events on the game container in that window.
  Inspect `Config.Healthcheck.Test` of the game container: expect
  `["NONE"]`.
* **W2 regression.** Pause the instance. From the host (or any LAN
  peer) open a TCP connection to `:tcpPort` and immediately close
  without sending any payload (`nc -z` or `python3 -c 'import socket;
  s=socket.socket(); s.connect(("HOST", PORT)); s.close()'`). Wait 10 s.
  Instance must still be paused.
* **W3 regression.** Pause the instance. Send a synthetic LAN-variant
  probe from the host:
  ```sh
  printf '\x17\xaa\xbb\xcc\x01\x0f\x24' | nc -u -w1 HOST 9231
  ```
  (Adjust the last two bytes to `<port LE>` for non-default ports.)
  Instance must still be paused 10 s later. Repeat with byte 4 in
  `{0x00, 0x7f, 0xff}` — all must echo locally without waking.

## 7. Pass criteria (ship gate)

* §1.1 + §1.2 fully green on the commit being released.
* §2 (all three sub-cases) pass locally on the operator's box.
* §4.1 + §4.3 + §4.4 + §4.6 pass on a clean staging host.
* §4.2 pass on at least one cross-network verification.
* §5 regression green.

Sections §4.5 and §6 are documented limitations, not blockers, until
follow-up work lands.
