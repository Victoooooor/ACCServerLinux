// SPDX-License-Identifier: Apache-2.0
//
// Tests for control_http.go. We drive Control through real HTTP rather than
// asserting on the Control internals, so the contract (verb + token gating +
// downstream relay drive) is verified end-to-end.

package main

import (
	"io"
	"net"
	"net/http"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

// recorderRelay implements LobbyKeepalive and counts Pause/Wake calls.
type recorderRelay struct {
	pauses atomic.Int32
	wakes  atomic.Int32
}

func (r *recorderRelay) Pause() { r.pauses.Add(1) }
func (r *recorderRelay) Wake()  { r.wakes.Add(1) }

// startControlHTTP picks an ephemeral port and returns the bound URL plus a
// Stop func. Real Control + real recorderRelay so we can verify the side
// effect of each request.
func startControlHTTP(t *testing.T, token string) (string, *Control, *recorderRelay, func()) {
	t.Helper()
	// Bind 127.0.0.1:0, snag the port, hand it to controlHTTP.
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	addr := ln.Addr().String()
	_ = ln.Close()

	ctl := NewControl("", "", token, 10*time.Millisecond, time.Hour)
	rel := &recorderRelay{}
	ctl.SetRelay(rel)

	s := newControlHTTP(addr, token, ctl)
	if err := s.Start(); err != nil {
		t.Fatalf("start: %v", err)
	}
	// Wait briefly for the listener to come up.
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		c, err := net.DialTimeout("tcp", addr, 50*time.Millisecond)
		if err == nil {
			_ = c.Close()
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	return "http://" + addr, ctl, rel, s.Stop
}

func TestControlHTTP_PauseWithValidTokenDrivesRelay(t *testing.T) {
	url, _, rel, stop := startControlHTTP(t, "secret-tok")
	defer stop()

	req, _ := http.NewRequest(http.MethodPost, url+"/pause", nil)
	req.Header.Set("X-Lazytainer-Token", "secret-tok")
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("status %d want 200", resp.StatusCode)
	}
	if got := rel.pauses.Load(); got != 1 {
		t.Fatalf("relay.Pause() called %d times, want 1", got)
	}
	if got := rel.wakes.Load(); got != 0 {
		t.Fatalf("relay.Wake() called %d times, want 0", got)
	}
}

func TestControlHTTP_WakeWithValidTokenDrivesRelay(t *testing.T) {
	url, _, rel, stop := startControlHTTP(t, "secret-tok")
	defer stop()

	req, _ := http.NewRequest(http.MethodPost, url+"/wake", nil)
	req.Header.Set("X-Lazytainer-Token", "secret-tok")
	resp, _ := http.DefaultClient.Do(req)
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("status %d", resp.StatusCode)
	}
	if got := rel.wakes.Load(); got != 1 {
		t.Fatalf("relay.Wake() called %d times, want 1", got)
	}
}

func TestControlHTTP_MissingTokenIs401(t *testing.T) {
	url, _, rel, stop := startControlHTTP(t, "secret-tok")
	defer stop()

	req, _ := http.NewRequest(http.MethodPost, url+"/pause", nil)
	// no token header
	resp, _ := http.DefaultClient.Do(req)
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("status %d want 401", resp.StatusCode)
	}
	if got := rel.pauses.Load(); got != 0 {
		t.Fatalf("relay.Pause() must NOT fire on missing token; got %d", got)
	}
}

func TestControlHTTP_WrongTokenIs401(t *testing.T) {
	url, _, rel, stop := startControlHTTP(t, "secret-tok")
	defer stop()

	req, _ := http.NewRequest(http.MethodPost, url+"/pause", strings.NewReader(""))
	req.Header.Set("X-Lazytainer-Token", "wrong-tok")
	resp, _ := http.DefaultClient.Do(req)
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("status %d want 401", resp.StatusCode)
	}
	if got := rel.pauses.Load(); got != 0 {
		t.Fatalf("relay.Pause() must NOT fire on wrong token; got %d", got)
	}
}

func TestControlHTTP_GetIs405(t *testing.T) {
	url, _, _, stop := startControlHTTP(t, "secret-tok")
	defer stop()
	resp, _ := http.Get(url + "/pause")
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusMethodNotAllowed {
		t.Fatalf("status %d want 405", resp.StatusCode)
	}
}

func TestControlHTTP_PauseIdempotent(t *testing.T) {
	url, _, rel, stop := startControlHTTP(t, "secret-tok")
	defer stop()
	for i := 0; i < 3; i++ {
		req, _ := http.NewRequest(http.MethodPost, url+"/pause", nil)
		req.Header.Set("X-Lazytainer-Token", "secret-tok")
		resp, _ := http.DefaultClient.Do(req)
		_, _ = io.Copy(io.Discard, resp.Body)
		resp.Body.Close()
	}
	// All three requests return 200; relay sees 3 Pause() calls (cheap to
	// re-fire — the relay itself is idempotent on the heartbeat goroutine).
	if got := rel.pauses.Load(); got != 3 {
		t.Fatalf("got %d pauses, want 3 (idempotent re-pause is fine)", got)
	}
}
