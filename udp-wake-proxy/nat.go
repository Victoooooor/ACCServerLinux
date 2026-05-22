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
