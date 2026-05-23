package main

import (
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"sync/atomic"
	"testing"
	"time"
)

func TestControlWakeDebounceAndPause(t *testing.T) {
	var wake, pause, tokenOK int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("X-Lazytainer-Token") == "tok" {
			atomic.AddInt32(&tokenOK, 1)
		}
		switch r.URL.Path {
		case "/wake":
			atomic.AddInt32(&wake, 1)
		case "/pause":
			atomic.AddInt32(&pause, 1)
		}
		w.WriteHeader(200)
	}))
	defer srv.Close()

	c := NewControl(srv.URL+"/wake", srv.URL+"/pause", "tok",
		50*time.Millisecond /*debounce*/, 120*time.Millisecond /*idle*/)
	c.Start()
	defer c.Stop()

	// Instance boots RUNNING. With no inbound traffic, the idle loop must pause
	// it once after the idle window — this is the regression: an idle-from-birth
	// instance must still get paused (old paused=true init never fired).
	time.Sleep(220 * time.Millisecond)
	if atomic.LoadInt32(&pause) != 1 {
		t.Fatalf("pause=%d want 1 (idle-from-boot must pause)", atomic.LoadInt32(&pause))
	}
	// While running (before that pause) a burst should NOT have woken anything —
	// the instance was already running. Confirm no spurious wake yet.
	if atomic.LoadInt32(&wake) != 0 {
		t.Fatalf("wake=%d want 0 before any pause", atomic.LoadInt32(&wake))
	}

	// Now that it's paused, a burst of inbound wakes once (debounced).
	for i := 0; i < 10; i++ {
		c.OnInbound()
	}
	time.Sleep(20 * time.Millisecond)
	if atomic.LoadInt32(&wake) != 1 {
		t.Fatalf("wake=%d want 1", atomic.LoadInt32(&wake))
	}

	// Go quiet again past idle: pause fires a second time.
	time.Sleep(220 * time.Millisecond)
	if atomic.LoadInt32(&pause) != 2 {
		t.Fatalf("pause=%d want 2", atomic.LoadInt32(&pause))
	}
	if atomic.LoadInt32(&tokenOK) < 3 {
		t.Fatal("token header missing")
	}
}

func TestTCPProxy(t *testing.T) {
	// upstream: echo one line
	ln, _ := net.Listen("tcp", "127.0.0.1:0")
	go func() { cn, _ := ln.Accept(); io.Copy(cn, cn) }()
	p := NewTCPProxy("127.0.0.1:0", ln.Addr().String(), func() {})
	// Disable the wake-discriminator threshold: this test sends 3 bytes
	// and would otherwise time out at the threshold pre-read. The
	// threshold itself is covered by TestTCPProxyWakeThreshold below.
	p.SetWakeThreshold(0, 0)
	if err := p.Start(); err != nil {
		t.Fatal(err)
	}
	defer p.Close()
	c, _ := net.Dial("tcp", p.LocalAddr())
	defer c.Close()
	c.Write([]byte("hi\n"))
	b := make([]byte, 3)
	io.ReadFull(c, b)
	if string(b) != "hi\n" {
		t.Fatalf("got %q", b)
	}
}

// Verify the wake-discriminator: a SYN-then-close client must NOT fire
// OnInbound (the lobby-detail probe case). Only a real join PSH that
// clears the threshold should wake. Discriminator covered in
// docs/server-roundtrips.md §C and the comment block in tcpproxy.go.
func TestTCPProxyWakeThresholdBlocksProbe(t *testing.T) {
	// Upstream is a TCP listener that just accepts; the test never gets
	// here because the proxy should drop the probe before dialing.
	ln, _ := net.Listen("tcp", "127.0.0.1:0")
	defer ln.Close()
	upstreamDialed := int32(0)
	go func() {
		for {
			cn, err := ln.Accept()
			if err != nil {
				return
			}
			atomic.AddInt32(&upstreamDialed, 1)
			_ = cn.Close()
		}
	}()

	var inboundFired int32
	p := NewTCPProxy("127.0.0.1:0", ln.Addr().String(),
		func() { atomic.AddInt32(&inboundFired, 1) })
	// Tight deadline so the test runs fast.
	p.SetWakeThreshold(64, 200*time.Millisecond)
	if err := p.Start(); err != nil {
		t.Fatal(err)
	}
	defer p.Close()

	// SYN-then-close: no payload after handshake.
	c, _ := net.Dial("tcp", p.LocalAddr())
	_ = c.Close()
	time.Sleep(350 * time.Millisecond)

	if got := atomic.LoadInt32(&inboundFired); got != 0 {
		t.Fatalf("OnInbound fired on SYN-then-close: %d", got)
	}
	if got := atomic.LoadInt32(&upstreamDialed); got != 0 {
		t.Fatalf("upstream dialed for a probe: %d", got)
	}
}

// Counterpart: a client that pushes the threshold worth of bytes (i.e.
// behaves like a real join) MUST fire OnInbound and the bytes MUST be
// replayed verbatim to the upstream.
func TestTCPProxyWakeThresholdFiresOnJoin(t *testing.T) {
	ln, _ := net.Listen("tcp", "127.0.0.1:0")
	defer ln.Close()
	upstreamRx := make(chan []byte, 1)
	go func() {
		cn, err := ln.Accept()
		if err != nil {
			return
		}
		defer cn.Close()
		buf := make([]byte, 1024)
		n, _ := cn.Read(buf)
		upstreamRx <- append([]byte(nil), buf[:n]...)
	}()

	var inboundFired int32
	p := NewTCPProxy("127.0.0.1:0", ln.Addr().String(),
		func() { atomic.AddInt32(&inboundFired, 1) })
	p.SetWakeThreshold(64, 2*time.Second)
	if err := p.Start(); err != nil {
		t.Fatal(err)
	}
	defer p.Close()

	join := make([]byte, 128)
	for i := range join {
		join[i] = byte(i)
	}
	c, _ := net.Dial("tcp", p.LocalAddr())
	defer c.Close()
	if _, err := c.Write(join); err != nil {
		t.Fatal(err)
	}

	select {
	case got := <-upstreamRx:
		if len(got) < 64 {
			t.Fatalf("upstream received only %d bytes", len(got))
		}
		// The first 64 bytes must match the join payload (replay path).
		for i := 0; i < 64; i++ {
			if got[i] != join[i] {
				t.Fatalf("byte %d: got %d want %d", i, got[i], join[i])
			}
		}
	case <-time.After(2 * time.Second):
		t.Fatal("upstream never received the replayed bytes")
	}
	if got := atomic.LoadInt32(&inboundFired); got != 1 {
		t.Fatalf("OnInbound fired %d times, want 1", got)
	}
}
