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

	// burst of inbound: wake fires once (debounced)
	for i := 0; i < 10; i++ {
		c.OnInbound()
	}
	time.Sleep(20 * time.Millisecond)
	if atomic.LoadInt32(&wake) != 1 {
		t.Fatalf("wake=%d want 1", atomic.LoadInt32(&wake))
	}

	// go quiet past idle: pause fires once
	time.Sleep(200 * time.Millisecond)
	if atomic.LoadInt32(&pause) != 1 {
		t.Fatalf("pause=%d want 1", atomic.LoadInt32(&pause))
	}
	if atomic.LoadInt32(&tokenOK) < 2 {
		t.Fatal("token header missing")
	}
}

func TestTCPProxy(t *testing.T) {
	// upstream: echo one line
	ln, _ := net.Listen("tcp", "127.0.0.1:0")
	go func() { cn, _ := ln.Accept(); io.Copy(cn, cn) }()
	p := NewTCPProxy("127.0.0.1:0", ln.Addr().String(), func() {})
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
