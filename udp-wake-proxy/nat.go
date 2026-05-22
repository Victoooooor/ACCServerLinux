package main

import (
	"net"
	"sync"
	"time"
)

// maxFlows caps the number of concurrent UDP flows to bound fd and goroutine
// use against a source-port flood.
const maxFlows = 4096

// flow holds the per-source-port upstream connection and last-activity timestamp.
// The conn field is a net.Conn (returned by net.Dial) so DNS is re-resolved on
// each new flow — matching how tcpproxy.go dials per connection.
type flow struct {
	conn net.Conn
	last time.Time
}

type UDPNAT struct {
	listenSpec  string
	upstreamStr string
	onInbound   func()        // called per inbound datagram (wake trigger; debounced by caller)
	idle        time.Duration // evict flows idle longer than this
	ln          *net.UDPConn
	mu          sync.Mutex
	flows       map[string]*flow
	quit        chan struct{}
}

func NewUDPNAT(listenSpec, upstream string, onInbound func(), idle time.Duration) *UDPNAT {
	return &UDPNAT{listenSpec: listenSpec, upstreamStr: upstream, onInbound: onInbound,
		idle: idle, flows: map[string]*flow{}, quit: make(chan struct{})}
}

func (n *UDPNAT) LocalAddr() string { return n.ln.LocalAddr().String() }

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
	go n.readLoop()
	go n.reaper()
	return nil
}

// Close shuts down the listener, signals the reaper, and closes all open
// per-flow upstream connections so upstreamLoop goroutines unblock and exit.
func (n *UDPNAT) Close() {
	close(n.quit)
	n.ln.Close()
	n.mu.Lock()
	for k, f := range n.flows {
		f.conn.Close()
		delete(n.flows, k)
	}
	n.mu.Unlock()
}

func (n *UDPNAT) readLoop() {
	buf := make([]byte, 2048)
	for {
		m, client, err := n.ln.ReadFromUDP(buf)
		if err != nil {
			return
		}
		if n.onInbound != nil {
			n.onInbound()
		}
		n.forward(client, buf[:m])
	}
}

func (n *UDPNAT) forward(client *net.UDPAddr, b []byte) {
	key := client.String()
	n.mu.Lock()
	f := n.flows[key]
	if f == nil {
		// Drop datagrams when the flow table is full to bound fd/goroutine use.
		if len(n.flows) >= maxFlows {
			n.mu.Unlock()
			return
		}
		// Dial by name each time so Docker DNS is re-resolved per new flow.
		// This mirrors tcpproxy.go's net.Dial("tcp", upstream) per connection
		// and keeps the proxy working even if the upstream IP changes.
		conn, err := net.Dial("udp", n.upstreamStr)
		if err != nil {
			n.mu.Unlock()
			return
		}
		f = &flow{conn: conn}
		n.flows[key] = f
		go n.upstreamLoop(client, conn) // replies → client
	}
	f.last = time.Now()
	n.mu.Unlock()
	f.conn.Write(b) //nolint:errcheck
}

func (n *UDPNAT) upstreamLoop(client *net.UDPAddr, conn net.Conn) {
	buf := make([]byte, 2048)
	for {
		m, err := conn.Read(buf)
		if err != nil {
			return
		}
		n.ln.WriteToUDP(buf[:m], client)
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
			now := time.Now()
			n.mu.Lock()
			for k, f := range n.flows {
				if now.Sub(f.last) > n.idle {
					f.conn.Close()
					delete(n.flows, k)
				}
			}
			n.mu.Unlock()
		}
	}
}
