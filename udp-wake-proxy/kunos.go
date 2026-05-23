// SPDX-License-Identifier: Apache-2.0
//
// kunos.go — TCP relay that keeps an ACC server's lobby session alive while
// the underlying accServer process is paused.
//
// Architecture (one paragraph):
//
//	accServer (paused container) ──TCP──► KunosRelay ──TCP──► Kunos:909
//
// While the instance is running, KunosRelay is a transparent byte pump in
// both directions. When the wake-proxy's idle loop fires Pause(), the relay
// stops forwarding upstream-bound bytes (the instance is frozen anyway and
// isn't writing), and a heartbeat goroutine takes over the upstream socket,
// emitting the static 16-byte ACC heartbeat (`0e 00 3a f2 07 00 00 00 06 00
// 00 00 00 00 00 0c`) every keepInterval. The upstream socket is the SAME
// one accServer originally registered on — Kunos's lobby never sees a fresh
// TCP, so it never invalidates the registration. On Wake() the heartbeat
// loop exits and transparent forwarding resumes; accServer's first write
// after SIGCONT flows through as if nothing happened.
//
// Two subtle behaviours worth knowing:
//
//   - Upstream writes are serialised by `upWriteMu` so a heartbeat write
//     cannot interleave with the forwarder's write at the boundary of Wake().
//   - Upstream → client bytes received DURING pause are dropped. They are
//     ACKs for our own keepalive heartbeats; accServer didn't send those
//     heartbeats and would not expect their acks on wake.
//
// Peer restriction (security N1): KunosRelay accepts only TCP connections
// whose remote IP resolves from `allowedPeerHost` — typically the netholder
// container's Docker DNS name (`netholder-<uuid>`). The relay binds to
// 0.0.0.0:9090 because the netholder and the wake-proxy live in DIFFERENT
// netns (separate Docker containers on the acc-instances bridge); loopback
// is not reachable. Without the peer check, any container on the bridge
// could MITM the lobby session. The check is done at accept time by
// re-resolving `allowedPeerHost` so a netholder restart that takes a new
// bridge IP is picked up on the next connection attempt.
//
// We intentionally do NOT fabricate a registration from scratch — that path
// fails because Kunos validates new registrations cryptographically (recon
// 2026-05-22). Sustaining an existing registration sidesteps that entirely.

package main

import (
	"log"
	"net"
	"sync"
	"sync/atomic"
	"time"
)

// staticHeartbeat is the 16-byte ACC lobby heartbeat: 2-byte u16-LE length
// header + 14-byte payload. Empirically identical across instances and over
// time — accServer sends this same byte sequence regardless of session state
// when no players are connected (which is, by definition, the state of a
// paused/idle server). See docs/wake-proxy-protocol.md for the capture
// methodology.
var staticHeartbeat = []byte{
	0x0e, 0x00,
	0x3a, 0xf2, 0x07, 0x00, 0x00, 0x00,
	0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x0c,
}

// KunosRelay accepts ONE active client TCP connection at a time (accServer
// only opens one connection to the lobby) and proxies it to Kunos. The
// relay's lifetime is bounded by the wake-proxy container itself; Stop()
// triggers graceful shutdown.
type KunosRelay struct {
	listenAddr      string
	upstreamAddr    string
	keepInterval    time.Duration
	allowedPeerHost string // DNS name of the only allowed source (empty = accept any; tests)

	// `paused` is an atomic.Bool so the per-byte copyUpstreamToClient hot
	// path can check it without taking any mutex. State transitions go
	// through Pause/Wake which use CompareAndSwap to avoid duplicate
	// heartbeat goroutines.
	paused atomic.Bool

	mu              sync.Mutex // guards currentUpstream only
	currentUpstream net.Conn

	upWriteMu sync.Mutex // serialises writes to currentUpstream

	ln   net.Listener
	quit chan struct{}
	wg   sync.WaitGroup
}

func NewKunosRelay(listenAddr, upstreamAddr string, keepInterval time.Duration) *KunosRelay {
	return &KunosRelay{
		listenAddr:   listenAddr,
		upstreamAddr: upstreamAddr,
		keepInterval: keepInterval,
		quit:         make(chan struct{}),
	}
}

// SetAllowedPeerHost enables the accept-time peer check. Pass the Docker
// DNS name of the upstream container (typically `netholder-<uuid>` under
// the lobby-keepalive overlay, or `acc-instance-<uuid>` otherwise). Empty
// string disables the check (tests + dev).
func (r *KunosRelay) SetAllowedPeerHost(h string) { r.allowedPeerHost = h }

func (r *KunosRelay) Start() error {
	ln, err := net.Listen("tcp", r.listenAddr)
	if err != nil {
		return err
	}
	r.ln = ln
	r.wg.Add(1)
	go r.acceptLoop()
	return nil
}

func (r *KunosRelay) LocalAddr() string { return r.ln.Addr().String() }

func (r *KunosRelay) acceptLoop() {
	defer r.wg.Done()
	for {
		client, err := r.ln.Accept()
		if err != nil {
			return // listener closed
		}
		if !r.peerAllowed(client.RemoteAddr()) {
			log.Printf("kunos-relay: rejected connection from %s (not %s)",
				client.RemoteAddr(), r.allowedPeerHost)
			_ = client.Close()
			continue
		}
		r.wg.Add(1)
		go func(c net.Conn) {
			defer r.wg.Done()
			r.handle(c)
		}(client)
	}
}

// peerAllowed returns true if the peer address matches the configured
// upstream DNS host. When allowedPeerHost is unset (tests), allow all.
// Resolution happens per-accept so the relay survives netholder restarts
// without state reloading.
func (r *KunosRelay) peerAllowed(remote net.Addr) bool {
	if r.allowedPeerHost == "" {
		return true
	}
	tcpAddr, ok := remote.(*net.TCPAddr)
	if !ok {
		return false
	}
	ips, err := net.LookupIP(r.allowedPeerHost)
	if err != nil {
		// DNS failure: fail closed. The legitimate caller is always
		// resolvable on the bridge; a transient resolver failure should not
		// be a backdoor to accept anyone.
		log.Printf("kunos-relay: peer DNS %s: %v", r.allowedPeerHost, err)
		return false
	}
	for _, ip := range ips {
		if ip.Equal(tcpAddr.IP) {
			return true
		}
	}
	return false
}

func (r *KunosRelay) handle(client net.Conn) {
	defer client.Close()

	up, err := net.Dial("tcp", r.upstreamAddr)
	if err != nil {
		log.Printf("kunos-relay: upstream dial %s: %v", r.upstreamAddr, err)
		return
	}
	// Kernel-level keepalive on the upstream side guards the connection from
	// being silently reaped by routers/firewalls during long pause windows
	// (kernel sends a probe regardless of whether we're actively writing).
	if tc, ok := up.(*net.TCPConn); ok {
		_ = tc.SetKeepAlive(true)
		_ = tc.SetKeepAlivePeriod(30 * time.Second)
	}

	r.mu.Lock()
	// If a previous client's upstream is still hanging around (race during
	// reconnect), close it first.
	if prev := r.currentUpstream; prev != nil {
		_ = prev.Close()
	}
	r.currentUpstream = up
	r.mu.Unlock()

	defer func() {
		r.mu.Lock()
		if r.currentUpstream == up {
			r.currentUpstream = nil
		}
		r.mu.Unlock()
		_ = up.Close()
	}()

	// One goroutine for each direction.
	done := make(chan struct{}, 2)
	go func() { r.copyClientToUpstream(client, up); done <- struct{}{} }()
	go func() { r.copyUpstreamToClient(up, client); done <- struct{}{} }()
	<-done
}

// copyClientToUpstream pumps accServer → Kunos. While paused, accServer is
// frozen so reads block — the forwarder simply parks. We don't need a paused
// check here because there's no data to forward.
func (r *KunosRelay) copyClientToUpstream(client net.Conn, up net.Conn) {
	buf := make([]byte, 4096)
	for {
		n, err := client.Read(buf)
		if err != nil {
			return
		}
		r.upWriteMu.Lock()
		_, werr := up.Write(buf[:n])
		r.upWriteMu.Unlock()
		if werr != nil {
			return
		}
	}
}

// copyUpstreamToClient pumps Kunos → accServer. During a pause window we
// drop the bytes (they're acks for our own keepalive heartbeats — accServer
// did not send those and would not expect their acks on wake).
//
// Per-byte hot path: `paused.Load()` is a lock-free atomic read; no mutex
// is taken anywhere in this loop.
func (r *KunosRelay) copyUpstreamToClient(up net.Conn, client net.Conn) {
	buf := make([]byte, 4096)
	for {
		n, err := up.Read(buf)
		if err != nil {
			return
		}
		if r.paused.Load() {
			continue // drop — see function comment
		}
		if _, err := client.Write(buf[:n]); err != nil {
			return
		}
	}
}

// Pause begins emitting keepalive heartbeats on the active upstream socket.
// If no client is connected (currentUpstream == nil), Pause is a no-op — the
// instance hasn't started yet, so there's nothing to sustain. CompareAndSwap
// guarantees only ONE heartbeat goroutine ever runs per Pause→Wake cycle.
func (r *KunosRelay) Pause() {
	if !r.paused.CompareAndSwap(false, true) {
		return // already paused
	}
	r.mu.Lock()
	up := r.currentUpstream
	r.mu.Unlock()
	if up == nil {
		return
	}
	r.wg.Add(1)
	go r.heartbeatLoop(up)
}

// Wake stops the heartbeat loop and resumes upstream→client forwarding. The
// loop observes !paused at its next tick and exits; bounded by keepInterval.
func (r *KunosRelay) Wake() {
	r.paused.Store(false)
}

func (r *KunosRelay) heartbeatLoop(up net.Conn) {
	defer r.wg.Done()
	t := time.NewTicker(r.keepInterval)
	defer t.Stop()
	for {
		select {
		case <-r.quit:
			return
		case <-t.C:
			if !r.paused.Load() {
				return
			}
			r.upWriteMu.Lock()
			_ = up.SetWriteDeadline(time.Now().Add(5 * time.Second))
			_, err := up.Write(staticHeartbeat)
			_ = up.SetWriteDeadline(time.Time{})
			r.upWriteMu.Unlock()
			if err != nil {
				log.Printf("kunos-relay: heartbeat write failed: %v", err)
				return // upstream dropped; nothing left to sustain
			}
		}
	}
}

// Stop tears the relay down. Closes the listener, signals any heartbeat
// goroutine, closes the current upstream so forwarders unblock, and waits.
func (r *KunosRelay) Stop() {
	select {
	case <-r.quit:
		return // already stopped
	default:
		close(r.quit)
	}
	if r.ln != nil {
		_ = r.ln.Close()
	}
	r.mu.Lock()
	if up := r.currentUpstream; up != nil {
		_ = up.Close()
	}
	r.mu.Unlock()
	r.wg.Wait()
}

