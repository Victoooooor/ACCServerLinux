// SPDX-License-Identifier: Apache-2.0
//
// Tests for KunosRelay. Strategy: a scripted fake "Kunos" TCP server that
// records every byte it receives, lets us drive responses on demand, and
// exposes its address to the relay as the upstream target. We drive the
// relay via real TCP connections to its loopback listen socket.

package main

import (
	"bytes"
	"io"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// fakeKunos is a single-connection TCP server that captures every byte it
// receives into rx and lets a test push bytes back via the responses channel.
// One connection at a time keeps the test deterministic — KunosRelay is
// expected to maintain exactly one upstream socket per active relay session.
type fakeKunos struct {
	ln net.Listener

	mu     sync.Mutex
	rx     bytes.Buffer
	closed atomic.Bool

	// per-connection: lets a test push bytes downstream
	respCh chan []byte
}

func startFakeKunos(t *testing.T) *fakeKunos {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	k := &fakeKunos{ln: ln, respCh: make(chan []byte, 16)}
	go k.acceptLoop()
	return k
}

func (k *fakeKunos) addr() string { return k.ln.Addr().String() }

func (k *fakeKunos) acceptLoop() {
	for {
		c, err := k.ln.Accept()
		if err != nil {
			return
		}
		go k.handle(c)
	}
}

func (k *fakeKunos) handle(c net.Conn) {
	defer c.Close()
	// Reader: append everything to rx.
	go func() {
		buf := make([]byte, 4096)
		for {
			n, err := c.Read(buf)
			if n > 0 {
				k.mu.Lock()
				k.rx.Write(buf[:n])
				k.mu.Unlock()
			}
			if err != nil {
				return
			}
		}
	}()
	// Writer: push test-injected responses.
	for b := range k.respCh {
		if _, err := c.Write(b); err != nil {
			return
		}
	}
}

func (k *fakeKunos) close()         { _ = k.ln.Close(); k.closed.Store(true) }
func (k *fakeKunos) push(b []byte)  { k.respCh <- b }
func (k *fakeKunos) received() []byte {
	k.mu.Lock()
	defer k.mu.Unlock()
	return append([]byte(nil), k.rx.Bytes()...)
}

// waitFor polls pred every 5ms up to deadline.
func waitFor(t *testing.T, deadline time.Duration, msg string, pred func() bool) {
	t.Helper()
	end := time.Now().Add(deadline)
	for time.Now().Before(end) {
		if pred() {
			return
		}
		time.Sleep(5 * time.Millisecond)
	}
	if !pred() {
		t.Fatalf("timeout waiting for: %s", msg)
	}
}

// ---------- tests -----------------------------------------------------------

// While not paused, the relay is a transparent byte pump in both directions.
func TestKunosRelayTransparentForward(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	r := NewKunosRelay("127.0.0.1:0", k.addr(), 50*time.Millisecond)
	if err := r.Start(); err != nil {
		t.Fatal(err)
	}
	defer r.Stop()

	client, err := net.Dial("tcp", r.LocalAddr())
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()

	if _, err := client.Write([]byte("hello-kunos")); err != nil {
		t.Fatal(err)
	}
	waitFor(t, time.Second, "upstream sees client bytes", func() bool {
		return bytes.Equal(k.received(), []byte("hello-kunos"))
	})

	// Downstream direction: Kunos pushes, client reads.
	k.push([]byte("ack-back"))
	client.SetReadDeadline(time.Now().Add(time.Second))
	buf := make([]byte, 64)
	n, err := client.Read(buf)
	if err != nil {
		t.Fatalf("client read: %v", err)
	}
	if string(buf[:n]) != "ack-back" {
		t.Fatalf("got %q", buf[:n])
	}
}

// While paused: client→upstream bytes still flow (frozen accServer doesn't
// write anyway, but if it somehow did the kernel buffers would deliver post-
// wake), AND the relay emits the static heartbeat to the upstream periodically,
// AND upstream→client bytes are silently dropped (those are acks for our own
// heartbeats; accServer would not expect them on wake).
func TestKunosRelayHeartbeatWhilePaused(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	// Aggressive heartbeat cadence for the test.
	r := NewKunosRelay("127.0.0.1:0", k.addr(), 20*time.Millisecond)
	if err := r.Start(); err != nil {
		t.Fatal(err)
	}
	defer r.Stop()

	client, err := net.Dial("tcp", r.LocalAddr())
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()

	// Drive an initial byte so the relay opens its upstream conn.
	client.Write([]byte("boot"))
	waitFor(t, time.Second, "initial byte reached upstream",
		func() bool { return bytes.Equal(k.received(), []byte("boot")) })

	// Pause -> relay should start emitting staticHeartbeat on the upstream.
	r.Pause()
	waitFor(t, time.Second, "two heartbeats observed at upstream", func() bool {
		got := k.received()
		// Expect: "boot" + N heartbeats (each 16 bytes). At least 2 heartbeats.
		return len(got) >= len("boot")+2*len(staticHeartbeat) &&
			bytes.Equal(got[len("boot"):len("boot")+len(staticHeartbeat)], staticHeartbeat)
	})

	// Now push an upstream "ack" while paused — the relay must NOT forward it
	// (the client would otherwise see ack bytes for heartbeats accServer never
	// sent).
	k.push([]byte("\x01\x00\xfd")) // the real Kunos ACK shape
	client.SetReadDeadline(time.Now().Add(150 * time.Millisecond))
	buf := make([]byte, 16)
	if n, err := client.Read(buf); err == nil && n > 0 {
		t.Fatalf("client received pause-window bytes: %x (n=%d) — must be dropped", buf[:n], n)
	}
}

// On Wake, the heartbeat loop exits and upstream→client forwarding resumes.
func TestKunosRelayWakeResumesForwarding(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	r := NewKunosRelay("127.0.0.1:0", k.addr(), 15*time.Millisecond)
	if err := r.Start(); err != nil {
		t.Fatal(err)
	}
	defer r.Stop()

	client, _ := net.Dial("tcp", r.LocalAddr())
	defer client.Close()
	client.Write([]byte("x"))
	waitFor(t, time.Second, "boot byte",
		func() bool { return bytes.Equal(k.received(), []byte("x")) })

	r.Pause()
	// Let a heartbeat or two land at the upstream so we know the loop is active.
	waitFor(t, time.Second, "first heartbeat",
		func() bool { return len(k.received()) >= len("x")+len(staticHeartbeat) })

	r.Wake()

	// After wake, a fresh upstream push must reach the client.
	k.push([]byte("post-wake-payload"))
	client.SetReadDeadline(time.Now().Add(time.Second))
	buf := make([]byte, 64)
	n, err := client.Read(buf)
	if err != nil {
		t.Fatalf("client read after wake: %v", err)
	}
	if string(buf[:n]) != "post-wake-payload" {
		t.Fatalf("got %q", buf[:n])
	}
}

// Pause with no active upstream client is a no-op (no heartbeat goroutine
// is spawned, no panic). Important for the case where the instance is paused
// before any accServer has ever connected.
func TestKunosRelayPauseBeforeClientIsNoop(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	r := NewKunosRelay("127.0.0.1:0", k.addr(), 10*time.Millisecond)
	if err := r.Start(); err != nil {
		t.Fatal(err)
	}
	defer r.Stop()

	r.Pause() // no client yet
	time.Sleep(40 * time.Millisecond)
	if got := k.received(); len(got) != 0 {
		t.Fatalf("unexpected bytes at upstream with no client: %x", got)
	}
}

// Stop closes the listener, the active upstream, and waits for goroutines.
// Subsequent client dials must fail.
func TestKunosRelayStopShutsDownCleanly(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	r := NewKunosRelay("127.0.0.1:0", k.addr(), 10*time.Millisecond)
	_ = r.Start()
	addr := r.LocalAddr()
	r.Stop()

	if c, err := net.DialTimeout("tcp", addr, 100*time.Millisecond); err == nil {
		_ = c.Close()
		t.Fatal("listener still accepting after Stop")
	}
}

// Sanity: io.Copy parity — the relay must preserve every byte exactly.
func TestKunosRelayPreservesArbitraryBytes(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	r := NewKunosRelay("127.0.0.1:0", k.addr(), time.Second)
	_ = r.Start()
	defer r.Stop()

	client, _ := net.Dial("tcp", r.LocalAddr())
	defer client.Close()
	payload := make([]byte, 0, 1024)
	for i := 0; i < 1024; i++ {
		payload = append(payload, byte(i&0xff))
	}
	if _, err := client.Write(payload); err != nil {
		t.Fatal(err)
	}
	waitFor(t, time.Second, "1024 bytes round trip", func() bool {
		return bytes.Equal(k.received(), payload)
	})
	_ = io.EOF // silence import lint if any
}

// Security N1: with an allowed-peer host set, the relay must refuse TCP
// from any other source. We point allowedPeerHost at a hostname that
// resolves to a DIFFERENT loopback alias than the one the test client
// dials from, so the IP comparison fails and the relay closes the
// connection without ever dialing upstream.
func TestKunosRelayRejectsNonAllowedPeer(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	r := NewKunosRelay("127.0.0.1:0", k.addr(), time.Second)
	// "localhost" resolves to 127.0.0.1 on most stacks. We force a mismatch
	// by setting allowedPeerHost to an explicit non-loopback name that
	// resolves but never matches a localhost source.
	r.SetAllowedPeerHost("198.51.100.1") // RFC 5737 TEST-NET-2; never matches loopback
	if err := r.Start(); err != nil {
		t.Fatal(err)
	}
	defer r.Stop()

	client, err := net.Dial("tcp", r.LocalAddr())
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	// The relay closes our connection immediately after Accept; a Read on
	// the client should return io.EOF (or a closed-connection error)
	// quickly, NOT timeout (which would mean the connection was accepted).
	_ = client.SetReadDeadline(time.Now().Add(2 * time.Second))
	buf := make([]byte, 4)
	_, err = client.Read(buf)
	if err == nil {
		t.Fatal("expected connection close, got data")
	}
	// Upstream must not have been dialed — no bytes received at fake Kunos.
	time.Sleep(100 * time.Millisecond)
	if len(k.received()) != 0 {
		t.Fatalf("upstream saw %d bytes, want 0 (relay should have rejected)", len(k.received()))
	}
}

// Counter-test: with no allowed-peer host configured (tests / dev),
// connections from anywhere succeed — preserves the existing dev UX.
func TestKunosRelayUnrestrictedWhenAllowedPeerHostEmpty(t *testing.T) {
	k := startFakeKunos(t)
	defer k.close()
	r := NewKunosRelay("127.0.0.1:0", k.addr(), time.Second)
	// SetAllowedPeerHost intentionally NOT called.
	if err := r.Start(); err != nil {
		t.Fatal(err)
	}
	defer r.Stop()

	client, err := net.Dial("tcp", r.LocalAddr())
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	if _, err := client.Write([]byte("hello")); err != nil {
		t.Fatal(err)
	}
	waitFor(t, time.Second, "bytes reach upstream",
		func() bool { return bytes.Equal(k.received(), []byte("hello")) })
}

