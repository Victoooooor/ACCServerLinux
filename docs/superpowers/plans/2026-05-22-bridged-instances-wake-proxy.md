# Bridged Instances + UDP Wake-Proxy — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Remove `--network=host` from ACC instances — run them bridged with published ports behind a per-instance UDP/TCP **wake-proxy sidecar** — closing finding C1 at the root and deleting the host firewall script.

**Architecture:** Each instance runs on the `acc-instances` bridge, exposing its game ports only on that bridge (no host publish). A small Go **wake-proxy** sidecar (per instance, bridged, no Docker access) publishes the host ports, NATs UDP + proxies TCP to the instance by Docker-DNS name, fires the controller's existing token-gated `/api/internal/instances/{id}/wake` on inbound-while-idle, and `/pause` after an idle timeout. The controller (only reacher of the now-internal socket-proxy) performs `docker pause`/`unpause`. `userland-proxy:false` keeps published-port latency at kernel-DNAT speed.

**Tech Stack:** Go 1.23 (sidecar; matches `lazytainer-fork`), C++20/Drogon (controller), Docker Compose, GoogleTest/ctest.

**Spec:** `docs/design-instance-bridge-wake-proxy.md`. **Read it first.**

**Pre-flight (host build env — `/tmp` was wiped on the last reboot):**
- Re-provision the local C++ build prefix OR build via Docker. Local prefix recipe in memory `local-build-prefix-tmp-acc`: build Drogon + liboath into `/tmp/acc-prefix`, patch its `FindSQLite3.cmake` with `if(NOT TARGET SQLite3_lib)`, then:
  `export PKG_CONFIG_PATH=/tmp/acc-prefix/lib/pkgconfig LD_LIBRARY_PATH=/tmp/acc-prefix/lib`
  `cmake -S controller -B controller/build -G Ninja -DCMAKE_PREFIX_PATH=/tmp/acc-prefix && cmake --build controller/build && ctest --test-dir controller/build`
- Go: `command -v go` (install `go` if missing — Arch pkg `go`).
- Docker works without sudo (group active).

---

## File structure

```
udp-wake-proxy/                      NEW — replaces lazytainer-fork/
├── go.mod
├── main.go                          env config + wiring
├── nat.go                           UDP NAT (per-client upstream, demux, eviction)
├── tcpproxy.go                      TCP forward
├── control.go                       wake/pause callbacks (debounced) + idle tracker
├── nat_test.go  control_test.go     unit tests
└── Dockerfile                       multi-stage, distroless, non-root

controller/src/api/instances/service.cpp   buildAccContainerSpec: bridge + portBindings
controller/src/lazytainer/sidecar.{hpp,cpp} SidecarManager → spawn wake-proxy (rename later)
controller/src/config.{hpp,cpp}             proxy image ref + acc-instances net name
docker/compose.yml                          socket-proxy internal-only; acc-instances net
docker/daemon.json.example          NEW — userland-proxy:false + log caps (operator copies to /etc/docker)
scripts/harden-host.sh              DELETE;  install-acc-server.sh: drop the reference
lazytainer-fork/                     DELETE
docs/architecture.md                reverse decision #2
docs/audit-security-selfhosted.md   C1 → fixed by de-host-net
```

---

# Phase 1 — wake-proxy sidecar (standalone, independently testable)

### Task 1: module scaffold + UDP NAT core (forward + per-client demux)

**Files:** Create `udp-wake-proxy/go.mod`, `udp-wake-proxy/nat.go`, `udp-wake-proxy/nat_test.go`

- [ ] **Step 1: `go.mod`**
```
module accserver/udp-wake-proxy

go 1.23
```

- [ ] **Step 2: Write the failing test** (`nat_test.go`) — proxy round-trips UDP and demuxes two clients to one upstream.
```go
package main

import (
	"net"
	"testing"
	"time"
)

// startEcho returns a UDP echo server addr; it appends nothing, just bounces.
func startEcho(t *testing.T) *net.UDPAddr {
	c, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil { t.Fatal(err) }
	go func() {
		b := make([]byte, 2048)
		for {
			n, a, err := c.ReadFromUDP(b)
			if err != nil { return }
			c.WriteToUDP(b[:n], a)
		}
	}()
	return c.LocalAddr().(*net.UDPAddr)
}

func TestNATRoundTrip(t *testing.T) {
	up := startEcho(t)
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() {}, 5*time.Second)
	if err := n.Start(); err != nil { t.Fatal(err) }
	defer n.Close()

	send := func(msg string) string {
		c, _ := net.Dial("udp", n.LocalAddr())
		defer c.Close()
		c.Write([]byte(msg))
		c.SetReadDeadline(time.Now().Add(time.Second))
		b := make([]byte, 64)
		k, err := c.Read(b)
		if err != nil { t.Fatalf("no echo for %q: %v", msg, err) }
		return string(b[:k])
	}
	if got := send("a"); got != "a" { t.Fatalf("client1 got %q", got) }
	if got := send("bb"); got != "bb" { t.Fatalf("client2 got %q", got) } // distinct src port = distinct flow
}
```

- [ ] **Step 3: Run it, verify it fails**
Run: `cd udp-wake-proxy && go test -run TestNATRoundTrip ./...`
Expected: FAIL — `undefined: NewUDPNAT`.

- [ ] **Step 4: Implement `nat.go`**
```go
package main

import (
	"net"
	"sync"
	"time"
)

type flow struct {
	up   *net.UDPConn
	last time.Time
}

type UDPNAT struct {
	listenSpec  string
	upstreamStr string
	onInbound   func()        // called per inbound datagram (wake trigger; debounced by caller)
	idle        time.Duration // evict flows idle longer than this
	ln          *net.UDPConn
	up          *net.UDPAddr
	mu          sync.Mutex
	flows       map[string]*flow
	quit        chan struct{}
}

func NewUDPNAT(listenSpec, upstream string, onInbound func(), idle time.Duration) *UDPNAT {
	return &UDPNAT{listenSpec: listenSpec, upstreamStr: upstream, onInbound: onInbound,
		idle: idle, flows: map[string]*flow{}, quit: make(chan struct{})}
}

func (n *UDPNAT) LocalAddr() string { return n.ln.LocalAddr().String() }

func (n *UDPNAT) Start() error {
	la, err := net.ResolveUDPAddr("udp", n.listenSpec)
	if err != nil { return err }
	if n.ln, err = net.ListenUDP("udp", la); err != nil { return err }
	// Upstream resolved lazily per-flow so a not-yet-running instance name still
	// resolves once Docker DNS has it; resolve once here is fine on a stable bridge.
	if n.up, err = net.ResolveUDPAddr("udp", n.upstreamStr); err != nil { return err }
	go n.readLoop()
	go n.reaper()
	return nil
}

func (n *UDPNAT) Close() { close(n.quit); n.ln.Close() }

func (n *UDPNAT) readLoop() {
	buf := make([]byte, 2048)
	for {
		m, client, err := n.ln.ReadFromUDP(buf)
		if err != nil { return }
		if n.onInbound != nil { n.onInbound() }
		n.forward(client, buf[:m])
	}
}

func (n *UDPNAT) forward(client *net.UDPAddr, b []byte) {
	key := client.String()
	n.mu.Lock()
	f := n.flows[key]
	if f == nil {
		uc, err := net.DialUDP("udp", nil, n.up)
		if err != nil { n.mu.Unlock(); return }
		f = &flow{up: uc}
		n.flows[key] = f
		go n.upstreamLoop(client, uc) // replies → client
	}
	f.last = time.Now()
	n.mu.Unlock()
	f.up.Write(b)
}

func (n *UDPNAT) upstreamLoop(client *net.UDPAddr, uc *net.UDPConn) {
	buf := make([]byte, 2048)
	for {
		m, err := uc.Read(buf)
		if err != nil { return }
		n.ln.WriteToUDP(buf[:m], client)
	}
}

func (n *UDPNAT) reaper() {
	t := time.NewTicker(n.idle / 2)
	defer t.Stop()
	for {
		select {
		case <-n.quit:
			return
		case <-t.C:
			now := time.Now()
			n.mu.Lock()
			for k, f := range n.flows {
				if now.Sub(f.last) > n.idle { f.up.Close(); delete(n.flows, k) }
			}
			n.mu.Unlock()
		}
	}
}
```

- [ ] **Step 5: Run, verify pass** — `go test -run TestNATRoundTrip ./...` → PASS.
- [ ] **Step 6: Commit** — `git add udp-wake-proxy && git commit -m "feat(proxy): UDP NAT core with per-client demux"`

---

### Task 2: flow eviction

**Files:** Modify `udp-wake-proxy/nat_test.go`

- [ ] **Step 1: Failing test** — flows map empties after idle.
```go
func TestNATEviction(t *testing.T) {
	up := startEcho(t)
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() {}, 100*time.Millisecond)
	n.Start(); defer n.Close()
	c, _ := net.Dial("udp", n.LocalAddr()); c.Write([]byte("x")); c.Close()
	time.Sleep(50 * time.Millisecond)
	n.mu.Lock(); have := len(n.flows); n.mu.Unlock()
	if have == 0 { t.Fatal("flow should exist before idle") }
	time.Sleep(300 * time.Millisecond)
	n.mu.Lock(); have = len(n.flows); n.mu.Unlock()
	if have != 0 { t.Fatalf("flow not evicted: %d", have) }
}
```
- [ ] **Step 2: Run** → PASS (reaper already implemented in Task 1; this locks the behavior). If flaky, widen sleeps.
- [ ] **Step 3: Commit** — `git commit -am "test(proxy): assert idle flow eviction"`

---

### Task 3: wake/pause control (debounced callbacks + idle tracker)

**Files:** Create `udp-wake-proxy/control.go`, `udp-wake-proxy/control_test.go`

- [ ] **Step 1: Failing test** — inbound fires wake once within the debounce window, with the token header; idle fires pause once.
```go
package main

import (
	"net/http"
	"net/http/httptest"
	"sync/atomic"
	"testing"
	"time"
)

func TestControlWakeDebounceAndPause(t *testing.T) {
	var wake, pause, tokenOK int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("X-Lazytainer-Token") == "tok" { atomic.AddInt32(&tokenOK, 1) }
		switch r.URL.Path {
		case "/wake":  atomic.AddInt32(&wake, 1)
		case "/pause": atomic.AddInt32(&pause, 1)
		}
		w.WriteHeader(200)
	}))
	defer srv.Close()

	c := NewControl(srv.URL+"/wake", srv.URL+"/pause", "tok",
		50*time.Millisecond /*debounce*/, 120*time.Millisecond /*idle*/)
	c.Start(); defer c.Stop()

	// burst of inbound: wake fires once (debounced)
	for i := 0; i < 10; i++ { c.OnInbound() }
	time.Sleep(20 * time.Millisecond)
	if atomic.LoadInt32(&wake) != 1 { t.Fatalf("wake=%d want 1", atomic.LoadInt32(&wake)) }

	// go quiet past idle: pause fires once
	time.Sleep(200 * time.Millisecond)
	if atomic.LoadInt32(&pause) != 1 { t.Fatalf("pause=%d want 1", atomic.LoadInt32(&pause)) }
	if atomic.LoadInt32(&tokenOK) < 2 { t.Fatal("token header missing") }
}
```

- [ ] **Step 2: Run** → FAIL (`undefined: NewControl`).
- [ ] **Step 3: Implement `control.go`**
```go
package main

import (
	"net/http"
	"sync"
	"time"
)

type Control struct {
	wakeURL, pauseURL, token string
	debounce, idle           time.Duration
	mu                       sync.Mutex
	lastInbound              time.Time
	lastWake                 time.Time
	paused                   bool // our belief; pause/wake are idempotent on the controller
	quit                     chan struct{}
}

func NewControl(wakeURL, pauseURL, token string, debounce, idle time.Duration) *Control {
	return &Control{wakeURL: wakeURL, pauseURL: pauseURL, token: token,
		debounce: debounce, idle: idle, paused: true, quit: make(chan struct{})}
}

func (c *Control) post(url string) {
	if url == "" { return }
	req, _ := http.NewRequest("POST", url, nil)
	if c.token != "" { req.Header.Set("X-Lazytainer-Token", c.token) }
	if resp, err := http.DefaultClient.Do(req); err == nil { resp.Body.Close() }
}

func (c *Control) OnInbound() {
	now := time.Now()
	c.mu.Lock()
	c.lastInbound = now
	fire := c.paused && now.Sub(c.lastWake) > c.debounce
	if fire { c.lastWake = now; c.paused = false }
	c.mu.Unlock()
	if fire { c.post(c.wakeURL) } // first packet may be lost during unpause; ACC client retransmits
}

func (c *Control) Start() { go c.loop() }
func (c *Control) Stop()  { close(c.quit) }

func (c *Control) loop() {
	t := time.NewTicker(c.idle / 3)
	defer t.Stop()
	for {
		select {
		case <-c.quit:
			return
		case <-t.C:
			c.mu.Lock()
			idleNow := !c.paused && time.Since(c.lastInbound) > c.idle
			if idleNow { c.paused = true }
			c.mu.Unlock()
			if idleNow { c.post(c.pauseURL) }
		}
	}
}
```
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** — `git commit -am "feat(proxy): debounced wake + idle pause callbacks"`

---

### Task 4: TCP forward (ACC tcp port)

**Files:** Create `udp-wake-proxy/tcpproxy.go`, add `TestTCPProxy` to `control_test.go`

- [ ] **Step 1: Failing test**
```go
func TestTCPProxy(t *testing.T) {
	// upstream: echo one line
	ln, _ := net.Listen("tcp", "127.0.0.1:0")
	go func() { cn, _ := ln.Accept(); io.Copy(cn, cn) }()
	p := NewTCPProxy("127.0.0.1:0", ln.Addr().String(), func() {})
	if err := p.Start(); err != nil { t.Fatal(err) }
	defer p.Close()
	c, _ := net.Dial("tcp", p.LocalAddr()); defer c.Close()
	c.Write([]byte("hi\n"))
	b := make([]byte, 3); io.ReadFull(c, b)
	if string(b) != "hi\n" { t.Fatalf("got %q", b) }
}
```
(add imports `io`, `net`)
- [ ] **Step 2: Run** → FAIL.
- [ ] **Step 3: Implement `tcpproxy.go`**
```go
package main

import (
	"io"
	"net"
)

type TCPProxy struct {
	listenSpec, upstream string
	onInbound            func()
	ln                   net.Listener
}

func NewTCPProxy(listenSpec, upstream string, onInbound func()) *TCPProxy {
	return &TCPProxy{listenSpec: listenSpec, upstream: upstream, onInbound: onInbound}
}
func (p *TCPProxy) LocalAddr() string { return p.ln.Addr().String() }
func (p *TCPProxy) Close()            { p.ln.Close() }

func (p *TCPProxy) Start() error {
	var err error
	if p.ln, err = net.Listen("tcp", p.listenSpec); err != nil { return err }
	go func() {
		for {
			c, err := p.ln.Accept()
			if err != nil { return }
			if p.onInbound != nil { p.onInbound() }
			go p.pipe(c)
		}
	}()
	return nil
}

func (p *TCPProxy) pipe(client net.Conn) {
	defer client.Close()
	up, err := net.Dial("tcp", p.upstream)
	if err != nil { return }
	defer up.Close()
	go io.Copy(up, client)
	io.Copy(client, up)
}
```
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** — `git commit -am "feat(proxy): TCP forward for the ACC tcp port"`

---

### Task 5: env config + `main.go` wiring

**Files:** Create `udp-wake-proxy/main.go`

- [ ] **Step 1: Implement `main.go`** (config from env; mirror lazytainer-fork's env names where sensible)
```go
package main

import (
	"log"
	"os"
	"strconv"
	"time"
)

func env(k, def string) string { if v := os.Getenv(k); v != "" { return v }; return def }
func envd(k string, def time.Duration) time.Duration {
	if v := os.Getenv(k); v != "" { if s, err := strconv.Atoi(v); err == nil { return time.Duration(s) * time.Second } }
	return def
}

func main() {
	upHost := env("PROXY_UPSTREAM_HOST", "")          // e.g. acc-instance-<uuid> (Docker DNS)
	udpL := env("PROXY_LISTEN_UDP", "")                // "9231"
	tcpL := env("PROXY_LISTEN_TCP", "")                // "9232"
	udpU := env("PROXY_UPSTREAM_UDP", udpL)
	tcpU := env("PROXY_UPSTREAM_TCP", tcpL)
	wakeURL := os.Getenv("LAZYTAINER_WAKE_CALLBACK_URL")
	pauseURL := os.Getenv("LAZYTAINER_PAUSE_CALLBACK_URL")
	token := os.Getenv("LAZYTAINER_CALLBACK_TOKEN")
	idle := envd("PROXY_IDLE_TIMEOUT", 1800*time.Second)
	flowIdle := envd("PROXY_FLOW_IDLE", 120*time.Second)

	if upHost == "" { log.Fatal("PROXY_UPSTREAM_HOST required") }
	ctl := NewControl(wakeURL, pauseURL, token, 5*time.Second, idle)
	ctl.Start()

	if udpL != "" {
		n := NewUDPNAT("0.0.0.0:"+udpL, upHost+":"+udpU, ctl.OnInbound, flowIdle)
		if err := n.Start(); err != nil { log.Fatalf("udp: %v", err) }
		log.Printf("udp %s -> %s:%s", udpL, upHost, udpU)
	}
	if tcpL != "" {
		p := NewTCPProxy("0.0.0.0:"+tcpL, upHost+":"+tcpU, ctl.OnInbound)
		if err := p.Start(); err != nil { log.Fatalf("tcp: %v", err) }
		log.Printf("tcp %s -> %s:%s", tcpL, upHost, tcpU)
	}
	select {} // run forever
}
```
- [ ] **Step 2: Build** — `cd udp-wake-proxy && go build ./... && go vet ./...` → no errors.
- [ ] **Step 3: Full test** — `go test ./...` → all PASS.
- [ ] **Step 4: Commit** — `git commit -am "feat(proxy): env config + main wiring"`

---

### Task 6: Dockerfile (multi-stage, non-root, minimal)

**Files:** Create `udp-wake-proxy/Dockerfile`

- [ ] **Step 1: Write it**
```dockerfile
# build
FROM golang:1.23-alpine AS build
WORKDIR /src
COPY go.mod ./
COPY *.go ./
RUN CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o /udp-wake-proxy .

# runtime — distroless static, non-root, no shell, no docker access needed
FROM gcr.io/distroless/static-debian12:nonroot
COPY --from=build /udp-wake-proxy /udp-wake-proxy
USER nonroot:nonroot
ENTRYPOINT ["/udp-wake-proxy"]
```
- [ ] **Step 2: Build** — `docker build -t acc-wake-proxy:dev udp-wake-proxy && docker tag acc-wake-proxy:dev acc-wake-proxy:latest`
Expected: builds; image is static + non-root.
- [ ] **Step 3: Smoke it** — run echo + proxy containers on a throwaway bridge, send a UDP datagram through, confirm echo (reuse the pattern from `/tmp/udp-latency-bench` or a 3-line `docker run`). Confirm `docker inspect` shows `User=nonroot`.
- [ ] **Step 4: Commit** — `git commit -am "feat(proxy): distroless non-root image"`

---

# Phase 2 — controller integration + infra

### Task 7: instances spawn on the bridge with published ports

**Files:** Modify `controller/src/api/instances/service.cpp` (`buildAccContainerSpec`), Test `controller/tests/api/instances/service_test.cpp`

- [ ] **Step 1: Failing test** — instance spec is bridged with port bindings, not host-net.
```cpp
TEST(BuildAccContainerSpec, BridgedWithPortBindings) {
    auto spec = acc::api::instances::buildAccContainerSpec(
        "uuid-1", "acc-server-wine:latest", 9231, 9232,
        "/srv/acc/cfg/uuid-1", "/srv/acc/binary");
    EXPECT_NE(spec.networkMode.value_or(""), "host");
    EXPECT_EQ(spec.networkMode.value_or(""), "acc-instances");
    ASSERT_FALSE(spec.portBindings.empty());
    // udp + tcp both bound on the host
    // (exact assertion matches the PortBinding struct in docker/types.hpp)
}
```
- [ ] **Step 2: Run** → FAIL (still `networkMode="host"`).
- [ ] **Step 3: Implement** — in `buildAccContainerSpec`, replace `spec.networkMode = "host";` with `spec.networkMode = "acc-instances";` and populate `spec.portBindings` for `{udpPort,"udp"}` and `{tcpPort,"tcp"}` to the same host port (mirror the existing `exposedPorts` block; the DTO field + `client.cpp` serializer already exist). NOTE: the **instance** keeps ports on the bridge; the host publish actually lives on the **proxy** (Task 8) — so here, do NOT host-publish on the instance; only set `networkMode` + `exposedPorts`. Adjust the test to assert `networkMode=="acc-instances"` and `exposedPorts` present, `portBindings` empty on the instance.
  (Decision: publish on the proxy, not the instance — keeps the instance fully unexposed on the host.)
- [ ] **Step 4: Run** → PASS.
- [ ] **Step 5: Commit** — `git commit -am "feat(instances): bridge instances on acc-instances net (de-host-net)"`

---

### Task 8: SidecarManager spawns the wake-proxy (replaces lazytainer)

**Files:** Modify `controller/src/lazytainer/sidecar.cpp` (`buildSpec`), `sidecar.hpp`, Test `controller/tests/lazytainer/sidecar_test.cpp`

- [ ] **Step 1: Failing test** — sidecar spec is the wake-proxy: bridged on `acc-instances`, **publishes** the instance's host ports, upstream points at the instance container name, carries wake/pause callback env + token, NO `DOCKER_HOST` env.
```cpp
TEST(SidecarBuildSpecTest, IsWakeProxyNotLazytainer) {
    auto client = makeUnusedClient();
    SidecarManager m{client, "acc-wake-proxy:latest"};
    auto cfg = makeBaseCfg(); // instanceId, udp/tcp ports, callback urls+token
    auto spec = m.buildSpec(cfg);
    EXPECT_EQ(spec.networkMode.value_or(""), "acc-instances");
    ASSERT_FALSE(spec.portBindings.empty());        // proxy owns the host publish
    bool hasUpstream=false, hasDockerHost=false;
    for (auto& e : spec.env) {
        if (e.rfind("PROXY_UPSTREAM_HOST=acc-instance-", 0) == 0) hasUpstream = true;
        if (e.rfind("DOCKER_HOST=", 0) == 0) hasDockerHost = true;
    }
    EXPECT_TRUE(hasUpstream);
    EXPECT_FALSE(hasDockerHost);                     // proxy needs NO docker access
}
```
- [ ] **Step 2: Run** → FAIL.
- [ ] **Step 3: Implement** — rewrite `buildSpec`: `image=acc-wake-proxy:latest`; `networkMode="acc-instances"`; `portBindings` for udp+tcp → host; `env` = `PROXY_UPSTREAM_HOST=acc-instance-<id>`, `PROXY_LISTEN_UDP/TCP`, `LAZYTAINER_WAKE_CALLBACK_URL`/`PAUSE`/`CALLBACK_TOKEN` (reuse existing cfg fields), `PROXY_IDLE_TIMEOUT`. Remove the `DOCKER_HOST`, `VERBOSE`, `IPV6_DISABLED`, `LAZYTAINER_SELF_NAME` lines and the `lazytainer.group.*` labels. Keep capDrop ALL + no-new-privileges + non-root user + read-only rootfs + resource limits + log config from H2/H4/M1/M5.
- [ ] **Step 4: Run** → PASS (update other sidecar tests that asserted lazytainer env/labels).
- [ ] **Step 5: Commit** — `git commit -am "feat(lazytainer): spawn wake-proxy sidecar; drop docker access"`

---

### Task 9: controller config — image ref + bridge net name

**Files:** Modify `controller/src/config.hpp/.cpp`, `main.cpp`, Test `controller/tests/...config`

- [ ] **Step 1: Failing test** — `CONTROLLER_WAKE_PROXY_IMAGE` (default `acc-wake-proxy:latest`) and `CONTROLLER_INSTANCE_NETWORK` (default `acc-instances`) parse from env.
- [ ] **Step 2-4:** add the two fields with env parsing (mirror existing knobs), wire into `SidecarManager` ctor + `buildAccContainerSpec` deps via `main.cpp`. Run → PASS.
- [ ] **Step 5: Commit** — `git commit -am "feat(config): wake-proxy image + instance network knobs"`

---

### Task 10: compose — socket-proxy internal-only + acc-instances net + daemon.json doc

**Files:** Modify `docker/compose.yml`; Create `docker/daemon.json.example`

- [ ] **Step 1:** In `compose.yml`: **delete** the `docker-socket-proxy` `ports: ["127.0.0.1:2375:2375"]` stanza (now internal-only). Add a top-level network `acc-instances` (external: the controller creates instances on it; declare it so compose creates it, or have the controller `NetworkCreate` it on boot). Keep all existing cap/limit/read_only hardening.
- [ ] **Step 2:** Create `docker/daemon.json.example`:
```json
{
  "userland-proxy": false,
  "log-driver": "json-file",
  "log-opts": { "max-size": "10m", "max-file": "3" }
}
```
- [ ] **Step 3: Verify** — `python3 -c "import yaml;yaml.safe_load(open('docker/compose.yml'))"` → OK. Confirm no `2375` host publish remains: `grep -n 2375 docker/compose.yml` shows only the internal `CONTROLLER_DOCKER_API_URL`.
- [ ] **Step 4: Commit** — `git commit -am "feat(docker): socket-proxy internal-only; userland-proxy:false; acc-instances net"`

---

### Task 11: delete the host script + lazytainer fork; update docs

**Files:** Delete `scripts/harden-host.sh`, `lazytainer-fork/`; Modify `scripts/install-acc-server.sh`, `docs/architecture.md`, `docs/audit-security-selfhosted.md`

- [ ] **Step 1:** `git rm scripts/harden-host.sh; git rm -r lazytainer-fork`. Remove the `harden-host.sh` reference from `install-acc-server.sh`'s "Next:" block.
- [ ] **Step 2:** `architecture.md`: reverse locked decision #2 — instances are **bridged + published behind the wake-proxy**, not host-net; document `userland-proxy:false`.
- [ ] **Step 3:** `audit-security-selfhosted.md` §C1: mark fixed by de-host-net (network isolation), note the firewall approach was superseded; H4 → the wake-proxy supersedes lazytainer (no docker access).
- [ ] **Step 4: Commit** — `git commit -am "chore: remove harden-host.sh + lazytainer-fork; update docs for de-host-net"`

---

### Task 12: end-to-end verification (Docker host)

**Files:** none (verification); update `scripts/smoke-test.sh` if assertions reference host-net.

- [ ] **Step 1:** Apply `daemon.json.example` → `/etc/docker/daemon.json`; `sudo systemctl restart docker`. **Verify the libnetwork#2423 risk:** publish a UDP echo container with `userland-proxy:false` and confirm a datagram round-trips (`bench`/`socat`). If broken on v29, fall back: keep `userland-proxy:true` (relay still works; ~15µs more) and note it.
- [ ] **Step 2:** Build images: `acc-wake-proxy:latest`, controller, `acc-server-wine:latest`. `cd docker && docker compose up -d --build`.
- [ ] **Step 3:** Create an instance via the API; confirm: instance container has **no host-net** (`docker inspect ... NetworkMode != host`), proxy publishes the ports, a UDP packet to the host port reaches the instance through the proxy, and from inside the instance `curl http://docker-socket-proxy:2375/version` and `curl 127.0.0.1:2375/version` **both fail** (C1 closed).
- [ ] **Step 4:** Idle → instance auto-pauses (proxy pause callback); send a packet → auto-wakes (proxy wake callback); a real/synthetic ACC client connects after wake. Confirm ACC client retransmits across the unpause (spec risk §7.2). 
- [ ] **Step 5:** `bash scripts/smoke-test.sh` → PASS. Full `ctest` green.
- [ ] **Step 6: Commit** — `git commit -am "test: e2e bridged-instance + wake-proxy verification"`

---

## Self-review notes
- **Spec coverage:** §2 decisions all mapped — bridge (T7), userland-proxy:false (T10/T12), wake-proxy sidecar (T1–6,8), socket-proxy internal-only (T10), harden-host.sh delete (T11), client-IP-NAT (T1), pause/wake (T3,T8,T12). 
- **Open risks** from spec §7 are exercised in T12 (userland-proxy UDP, ACC retransmit, scale, wake latency).
- **Naming consistency:** `PROXY_UPSTREAM_HOST`, callback env reuse `LAZYTAINER_*` names (controller already emits them — keep to avoid churn), `acc-instances` net, `acc-wake-proxy:latest` image used consistently T5/T6/T8/T9.
- **Decision locked in T7/T8:** host publish lives on the **proxy**, instance stays unexposed on the host — so T7 sets only `networkMode`+`exposedPorts` on the instance, `portBindings` on the proxy (T8).
