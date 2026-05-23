package main

import (
	"encoding/binary"
	"net"
	"sync"
	"sync/atomic"
	"time"
)

// maxFlows caps the number of concurrent UDP flows to bound fd and goroutine
// use against a source-port flood.
const maxFlows = 4096

// flowKey is the comparable struct used as the map key. Built once per
// inbound datagram from the source UDP address — avoids allocating the
// "ip:port" string per packet that `(*net.UDPAddr).String()` would do.
// IP is normalised to its 16-byte representation (v4-in-v6 mapping) so a
// single byte-array layout covers both address families.
type flowKey struct {
	ip   [16]byte
	port uint16
}

func makeFlowKey(addr *net.UDPAddr) flowKey {
	var k flowKey
	if ip := addr.IP.To16(); ip != nil {
		copy(k.ip[:], ip)
	}
	k.port = uint16(addr.Port) //nolint:gosec
	return k
}

// flow holds the per-source-port upstream connection and last-activity
// timestamp. `last` is an atomic so the per-datagram hot path can refresh
// it without taking any mutex (the previous implementation took the global
// `mu` once per packet).
type flow struct {
	conn net.Conn
	last atomic.Int64 // unix nanoseconds
}

type UDPNAT struct {
	listenSpec  string
	upstreamStr string
	listenPort  uint16        // listenSpec's port; used by the ping-probe classifier
	onInbound   func()        // called per inbound datagram (wake trigger; debounced by caller)
	idle        time.Duration // evict flows idle longer than this
	ln          *net.UDPConn

	// Flow table layout: `flows` is a lock-free read map. Steady-state
	// lookups (every datagram from a known src port) hit Load + atomic
	// store and never block. The `newMu` mutex serialises CREATION of new
	// flows only — Dial + count-increment + Store under the mutex — so a
	// burst of first-datagrams from 4096 sources can't race the cap check.
	flows     sync.Map     // flowKey -> *flow
	flowCount atomic.Int32 // bounded by maxFlows
	newMu     sync.Mutex   // covers the slow path: Dial + flows.Store + flowCount.Add

	quit chan struct{}
}

func NewUDPNAT(listenSpec, upstream string, onInbound func(), idle time.Duration) *UDPNAT {
	// Parse the listen port up front so the per-packet classifier can compare
	// without re-allocating. Failure to parse is non-fatal: listenPort==0 just
	// means the classifier won't ever match (every packet falls to the
	// forward path), which is the safe default if the operator passed a name.
	var port uint16
	if _, p, err := net.SplitHostPort(listenSpec); err == nil {
		if pa, err := net.LookupPort("udp", p); err == nil {
			port = uint16(pa) //nolint:gosec
		}
	}
	return &UDPNAT{listenSpec: listenSpec, upstreamStr: upstream,
		listenPort: port, onInbound: onInbound,
		idle: idle, quit: make(chan struct{})}
}

// isBrowserPingProbe reports whether `pkt` is the ACC server-browser latency
// probe — a stateless 7-byte UDP datagram of the form
//
//	0x17 <3-byte nonce> <flag-byte> <serverUdpPort u16 LE>
//
// Recon notes (updated 2026-05-23):
//   - The trailing 2 bytes encode the destination server's UDP listen port
//     (so `9231` → `0f 24`, `9235` → `13 24`). Empirically stable across
//     every probe captured.
//   - Byte 0 is always `0x17`.
//   - Bytes 1-3 are a per-client nonce.
//   - Byte 4 was originally documented as `0x00`, based on captures from
//     external worldwide clients. A LAN/own-network ACC client (observed
//     2026-05-23 at /tmp/accrecon/wake5.pcap) sends the SAME 7-byte probe
//     with byte 4 = `0x01`. Both forms are pings — the previous strict
//     `pkt[4] == 0x00` check forwarded LAN probes to the upstream and
//     woke paused servers from the operator's own server-browser. We now
//     accept any flag byte at position 4 (only 0x00 / 0x01 have been
//     observed in the wild, but the field is a u8 — accept the full range
//     rather than maintain an allow-list that the next ACC patch might
//     extend without notice).
//
// Server's correct reply is to echo the exact 7 bytes back to the source.
//
// Treating these probes as "not real activity" is what makes wake-on-idle
// viable for a lobby-listed server: hundreds of clients refreshing the
// browser would otherwise keep the idle timer permanently reset. The
// remaining anchors (length == 7, byte 0 == 0x17, bytes 5-6 == listenPort)
// are tight enough to distinguish a probe from any plausible 7-byte
// gameplay datagram — ACC gameplay UDP payloads are much larger.
func isBrowserPingProbe(pkt []byte, listenPort uint16) bool {
	return len(pkt) == 7 &&
		pkt[0] == 0x17 &&
		binary.LittleEndian.Uint16(pkt[5:7]) == listenPort
}

func (n *UDPNAT) LocalAddr() string { return n.ln.LocalAddr().String() }

// FlowCount returns the current number of live UDP flows. Cheap (single
// atomic load) — exposed for tests that previously inspected the internal
// map directly under the old mutex layout.
func (n *UDPNAT) FlowCount() int { return int(n.flowCount.Load()) }

// Start binds the listen socket and launches the read loop and reaper.
// It does NOT resolve the upstream address — DNS is resolved per-flow in
// forward() so the proxy starts successfully even if the instance container
// is not yet running, and picks up a new IP if the instance restarts.
func (n *UDPNAT) Start() error {
	la, err := net.ResolveUDPAddr("udp", n.listenSpec)
	if err != nil {
		return err
	}
	if n.ln, err = net.ListenUDP("udp", la); err != nil {
		return err
	}
	// Refresh listenPort from the actually-bound address — the ctor's parse
	// returns 0 for placeholder ":0" listens (common in tests).
	if addr, ok := n.ln.LocalAddr().(*net.UDPAddr); ok {
		n.listenPort = uint16(addr.Port) //nolint:gosec
	}
	go n.readLoop()
	go n.reaper()
	return nil
}

// Close shuts down the listener, signals the reaper, and closes all open
// per-flow upstream connections so upstreamLoop goroutines unblock and exit.
func (n *UDPNAT) Close() {
	close(n.quit)
	n.ln.Close()
	n.flows.Range(func(k, v any) bool {
		v.(*flow).conn.Close()
		n.flows.Delete(k)
		n.flowCount.Add(-1)
		return true
	})
}

func (n *UDPNAT) readLoop() {
	buf := make([]byte, 2048)
	for {
		m, client, err := n.ln.ReadFromUDP(buf)
		if err != nil {
			return
		}
		pkt := buf[:m]
		// Browser-ping probes are answered locally without waking the instance
		// or resetting the idle timer. This is the entire reason a lobby-listed
		// server can still go idle: query-list refreshes from hundreds of
		// clients would otherwise count as activity.
		if isBrowserPingProbe(pkt, n.listenPort) {
			n.ln.WriteToUDP(pkt, client) //nolint:errcheck
			continue
		}
		if n.onInbound != nil {
			n.onInbound()
		}
		// Cache time.Now() once per iteration — readLoop is the only writer of
		// each flow's `last` field, so a single timestamp per inbound datagram
		// is fine and saves a syscall on the hot path.
		n.forward(client, pkt, time.Now().UnixNano())
	}
}

func (n *UDPNAT) forward(client *net.UDPAddr, b []byte, nowNanos int64) {
	key := makeFlowKey(client)

	// Fast path: known flow. No mutex; both the map read and the timestamp
	// update are lock-free.
	if v, ok := n.flows.Load(key); ok {
		f := v.(*flow)
		f.last.Store(nowNanos)
		f.conn.Write(b) //nolint:errcheck
		return
	}

	// Slow path: new flow. Serialise creation so the cap check is honest and
	// we don't open two upstream conns for the same key under contention.
	n.newMu.Lock()
	if v, ok := n.flows.Load(key); ok {
		// Won the race after taking the lock — another goroutine created it.
		n.newMu.Unlock()
		f := v.(*flow)
		f.last.Store(nowNanos)
		f.conn.Write(b) //nolint:errcheck
		return
	}
	if int(n.flowCount.Load()) >= maxFlows {
		n.newMu.Unlock()
		return
	}
	// Dial by name each time so Docker DNS is re-resolved per new flow.
	// This mirrors tcpproxy.go's net.Dial("tcp", upstream) per connection
	// and keeps the proxy working even if the upstream IP changes.
	conn, err := net.Dial("udp", n.upstreamStr)
	if err != nil {
		n.newMu.Unlock()
		return
	}
	f := &flow{conn: conn}
	f.last.Store(nowNanos)
	n.flows.Store(key, f)
	n.flowCount.Add(1)
	n.newMu.Unlock()

	go n.upstreamLoop(client, conn) // replies → client
	f.conn.Write(b)                  //nolint:errcheck
}

func (n *UDPNAT) upstreamLoop(client *net.UDPAddr, conn net.Conn) {
	buf := make([]byte, 2048)
	for {
		m, err := conn.Read(buf)
		if err != nil {
			return
		}
		n.ln.WriteToUDP(buf[:m], client) //nolint:errcheck
	}
}

func (n *UDPNAT) reaper() {
	// Worst-case eviction latency is up to ~1.5×idle: the ticker fires at
	// idle/2, and a flow crosses the threshold at most idle/2 before the
	// next tick.
	t := time.NewTicker(n.idle / 2)
	defer t.Stop()
	for {
		select {
		case <-n.quit:
			return
		case <-t.C:
			cutoff := time.Now().Add(-n.idle).UnixNano()
			// Range is safe to call concurrently with Load/Store on sync.Map.
			// CompareAndDelete only succeeds if the value pointer hasn't been
			// replaced — protecting against a concurrent re-add for the same
			// key (which would replace `f` with a different pointer).
			n.flows.Range(func(k, v any) bool {
				f := v.(*flow)
				if f.last.Load() < cutoff {
					if n.flows.CompareAndDelete(k, v) {
						f.conn.Close()
						n.flowCount.Add(-1)
					}
				}
				return true
			})
		}
	}
}
