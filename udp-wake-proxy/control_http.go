// SPDX-License-Identifier: Apache-2.0
//
// control_http.go — token-gated HTTP server exposing `POST /pause` and
// `POST /wake`. Lets the controller drive the wake-proxy's pause/wake state
// for operator-initiated transitions (e.g. the UI's pause button), which
// would otherwise leave the relay in pass-through mode while the underlying
// container is frozen — the upstream Kunos socket goes silent and Kunos
// drops the listing after its own timeout.
//
// Auth: `X-Lazytainer-Token` header must equal the wake-proxy's configured
// `LAZYTAINER_CALLBACK_TOKEN`. Same 256-bit per-instance secret already used
// for the wake-proxy → controller direction; we just authenticate the
// reverse flow with the same shared value. Constant-time compare via
// crypto/subtle.
//
// Listener binds inside the wake-proxy container; only reachable from the
// `acc-instances` bridge (controller joins it). No host-port publishing.

package main

import (
	"crypto/subtle"
	"log"
	"net"
	"net/http"
	"time"
)

type controlHTTP struct {
	listenAddr string
	token      string
	ctl        *Control

	srv *http.Server
}

func newControlHTTP(listenAddr, token string, ctl *Control) *controlHTTP {
	return &controlHTTP{listenAddr: listenAddr, token: token, ctl: ctl}
}

func (s *controlHTTP) Start() error {
	mux := http.NewServeMux()
	mux.HandleFunc("/pause", s.gated(s.ctl.ForcePause))
	mux.HandleFunc("/wake", s.gated(s.ctl.ForceWake))

	s.srv = &http.Server{
		Addr:         s.listenAddr,
		Handler:      mux,
		ReadTimeout:  5 * time.Second,
		WriteTimeout: 5 * time.Second,
		IdleTimeout:  30 * time.Second,
	}
	ln, err := net.Listen("tcp", s.listenAddr) //nolint:gosec
	if err != nil {
		return err
	}
	go func() {
		if err := s.srv.Serve(ln); err != nil && err != http.ErrServerClosed {
			log.Printf("control-http: serve %v", err)
		}
	}()
	return nil
}

func (s *controlHTTP) Stop() {
	if s.srv != nil {
		_ = s.srv.Close()
	}
}

// gated wraps an action with method + token enforcement.
//
//   - 405 if the verb isn't POST (prevents accidental browser triggers).
//   - 401 on missing or mismatching token. Constant-time compare so the
//     server can't be used as an oracle to leak the token a byte at a time.
//   - 200 on success; action runs synchronously on the request goroutine.
//     Actions are cheap (atomic flag flip + at most one goroutine spawn).
func (s *controlHTTP) gated(action func()) http.HandlerFunc {
	expected := []byte(s.token)
	return func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		got := []byte(r.Header.Get("X-Lazytainer-Token"))
		if len(expected) == 0 || subtle.ConstantTimeCompare(expected, got) != 1 {
			http.Error(w, "unauthorized", http.StatusUnauthorized)
			return
		}
		action()
		w.WriteHeader(http.StatusOK)
	}
}
