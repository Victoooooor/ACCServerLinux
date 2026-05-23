// SPDX-License-Identifier: MIT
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
// We intentionally do NOT fabricate a registration from scratch — that path
// fails because Kunos validates new registrations cryptographically (recon
// 2026-05-22). Sustaining an existing registration sidesteps that entirely.

package main

import (
	"log"
	"net"
	"sync"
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
	listenAddr   string
	upstreamAddr string
	keepInterval time.Duration

	mu              sync.Mutex
	paused          bool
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
		r.wg.Add(1)
		go func(c net.Conn) {
			defer r.wg.Done()
			r.handle(c)
		}(client)
	}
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
func (r *KunosRelay) copyUpstreamToClient(up net.Conn, client net.Conn) {
	buf := make([]byte, 4096)
	for {
		n, err := up.Read(buf)
		if err != nil {
			return
		}
		r.mu.Lock()
		paused := r.paused
		r.mu.Unlock()
		if paused {
			continue // drop — see function comment
		}
		if _, err := client.Write(buf[:n]); err != nil {
			return
		}
	}
}

// Pause begins emitting keepalive heartbeats on the active upstream socket.
// If no client is connected (currentUpstream == nil), Pause is a no-op — the
// instance hasn't started yet, so there's nothing to sustain.
func (r *KunosRelay) Pause() {
	r.mu.Lock()
	if r.paused {
		r.mu.Unlock()
		return
	}
	r.paused = true
	up := r.currentUpstream
	r.mu.Unlock()
	if up == nil {
		return
	}
	r.wg.Add(1)
	go r.heartbeatLoop(up)
}

// Wake stops the heartbeat loop and resumes upstream→client forwarding. The
// loop observes the !paused flag at its next tick and exits; bounded by
// keepInterval.
func (r *KunosRelay) Wake() {
	r.mu.Lock()
	r.paused = false
	r.mu.Unlock()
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
			r.mu.Lock()
			paused := r.paused
			r.mu.Unlock()
			if !paused {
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
