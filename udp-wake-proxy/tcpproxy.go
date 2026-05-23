// SPDX-License-Identifier: Apache-2.0
//
// TCPProxy — accept a client TCP connection, optionally wake the upstream
// via OnInbound, then bridge bytes in both directions.
//
// Wake heuristic (security-relevant, see audit-security-selfhosted.md
// round 2 N7): a bare TCP SYN is NOT enough to wake the upstream.
//
//   The ACC server-browser's "hover/select" UX (and some load-balancer
//   health probes) open a TCP connection to the game port to fetch
//   server-side detail, but DO NOT proceed to the join handshake. If we
//   call OnInbound on every accept, every such probe wakes the paused
//   instance, defeating idle-pause entirely (operator-confirmed
//   2026-05-23 — paused servers were waking from lobby browser searches).
//
//   Mitigation: after accept, wait briefly for the client to push enough
//   payload bytes to look like a real join. The 2026-05-22 ACC join
//   handshake recon shows the first PSH after the TCP ACK is a single
//   length-prefixed message of ~418 bytes (Steam game-server-login token
//   + ACC version + Steam team name; see docs/server-roundtrips.md §C).
//   A lobby-detail probe either closes immediately or sends a much
//   shorter info-request frame; in either case it cannot clear the
//   wakeMinBytes threshold below.
//
// If the client clears the threshold, we replay the buffered head to the
// upstream after Dial succeeds, then pump bytes both ways with io.Copy.
// If the client closes / stalls / times out before reaching the
// threshold, the connection is dropped silently and OnInbound is NOT
// called.

package main

import (
	"io"
	"net"
	"time"
)

const (
	// defaultWakeMinBytes — minimum bytes the client must push in the
	// first PSH-window before we fire OnInbound. The recon'd ACC join
	// PSH is ~418 bytes; lobby-detail probes are either zero-byte (SYN
	// then FIN) or short info requests. 64 leaves comfortable margin in
	// both directions.
	defaultWakeMinBytes = 64

	// defaultWakePreReadDeadline — how long we wait for the client to
	// send enough bytes after accept. ACC clients send the join PSH
	// within ~1ms of completing the TCP handshake; 3 seconds is
	// generous and matches the order of magnitude of ACC's own join-
	// retry window.
	defaultWakePreReadDeadline = 3 * time.Second
)

type TCPProxy struct {
	listenSpec, upstream string
	onInbound            func()
	wakeMinBytes         int
	wakePreReadDeadline  time.Duration
	ln                   net.Listener
}

func NewTCPProxy(listenSpec, upstream string, onInbound func()) *TCPProxy {
	return &TCPProxy{
		listenSpec:          listenSpec,
		upstream:            upstream,
		onInbound:           onInbound,
		wakeMinBytes:        defaultWakeMinBytes,
		wakePreReadDeadline: defaultWakePreReadDeadline,
	}
}

// SetWakeThreshold overrides the pre-read discriminator for tests / dev.
// Pass min=0 to disable the threshold (wake on every accept — the
// pre-fix behaviour). Negative values silently clamp to 0.
func (p *TCPProxy) SetWakeThreshold(minBytes int, deadline time.Duration) {
	if minBytes < 0 {
		minBytes = 0
	}
	p.wakeMinBytes = minBytes
	p.wakePreReadDeadline = deadline
}
func (p *TCPProxy) LocalAddr() string { return p.ln.Addr().String() }
func (p *TCPProxy) Close()            { p.ln.Close() }

func (p *TCPProxy) Start() error {
	var err error
	if p.ln, err = net.Listen("tcp", p.listenSpec); err != nil {
		return err
	}
	go func() {
		for {
			c, err := p.ln.Accept()
			if err != nil {
				return
			}
			// OnInbound is no longer called here — it fires inside pipe()
			// only AFTER the client has pushed enough bytes to look like
			// a real join (see comment at top).
			go p.pipe(c)
		}
	}()
	return nil
}

func (p *TCPProxy) pipe(client net.Conn) {
	defer client.Close()

	// --- Phase 1: pre-read to discriminate join vs lobby-detail probe ---
	head := make([]byte, 4096)
	total := 0
	if p.wakeMinBytes > 0 {
		_ = client.SetReadDeadline(time.Now().Add(p.wakePreReadDeadline))
		for total < p.wakeMinBytes {
			n, err := client.Read(head[total:])
			if err != nil {
				// EOF, timeout, or RST before reaching the threshold.
				// This is the lobby-detail / health-probe case — drop
				// silently, do NOT wake.
				return
			}
			total += n
			if total >= len(head) {
				break
			}
		}
		_ = client.SetReadDeadline(time.Time{})
	}

	// --- Phase 2: real join detected. Fire wake + connect upstream. ---
	if p.onInbound != nil {
		p.onInbound()
	}

	up, err := net.Dial("tcp", p.upstream)
	if err != nil {
		return
	}
	defer up.Close()

	// Replay the buffered head (if any) before bridging the rest.
	if total > 0 {
		if _, err := up.Write(head[:total]); err != nil {
			return
		}
	}

	// --- Phase 3: bridge both directions. ---
	go io.Copy(up, client)
	io.Copy(client, up)
}
