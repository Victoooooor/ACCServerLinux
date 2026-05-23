package main

import (
	"net"
	"testing"
	"time"
)

// startEcho returns a UDP echo server addr; it appends nothing, just bounces.
func startEcho(t *testing.T) *net.UDPAddr {
	c, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	go func() {
		b := make([]byte, 2048)
		for {
			n, a, err := c.ReadFromUDP(b)
			if err != nil {
				return
			}
			c.WriteToUDP(b[:n], a)
		}
	}()
	return c.LocalAddr().(*net.UDPAddr)
}

func TestNATRoundTrip(t *testing.T) {
	up := startEcho(t)
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() {}, 5*time.Second)
	if err := n.Start(); err != nil {
		t.Fatal(err)
	}
	defer n.Close()

	send := func(msg string) string {
		c, _ := net.Dial("udp", n.LocalAddr())
		defer c.Close()
		c.Write([]byte(msg))
		c.SetReadDeadline(time.Now().Add(time.Second))
		b := make([]byte, 64)
		k, err := c.Read(b)
		if err != nil {
			t.Fatalf("no echo for %q: %v", msg, err)
		}
		return string(b[:k])
	}
	if got := send("a"); got != "a" {
		t.Fatalf("client1 got %q", got)
	}
	if got := send("bb"); got != "bb" {
		t.Fatalf("client2 got %q", got)
	} // distinct src port = distinct flow
}

// Browser-ping probes must be answered locally — they must NOT reach the
// upstream and must NOT call onInbound (otherwise the lobby-list ping storm
// would keep the idle timer permanently reset).
func TestNATBrowserPingEchoedLocallyNotForwarded(t *testing.T) {
	up := startEcho(t)
	inboundCalled := 0
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() { inboundCalled++ }, 5*time.Second)
	if err := n.Start(); err != nil {
		t.Fatal(err)
	}
	defer n.Close()

	// Build a probe matching our listen port's encoding.
	_, portStr, _ := net.SplitHostPort(n.LocalAddr())
	portNum, _ := net.LookupPort("udp", portStr)
	probe := []byte{0x17, 0xa8, 0xa3, 0x5f, 0x00, byte(portNum & 0xff), byte((portNum >> 8) & 0xff)}

	c, _ := net.Dial("udp", n.LocalAddr())
	defer c.Close()
	c.Write(probe)
	c.SetReadDeadline(time.Now().Add(time.Second))
	rx := make([]byte, 64)
	k, err := c.Read(rx)
	if err != nil {
		t.Fatalf("no echo: %v", err)
	}
	if string(rx[:k]) != string(probe) {
		t.Fatalf("echo mismatch: got %x want %x", rx[:k], probe)
	}
	// The upstream MUST not have seen this packet, and onInbound MUST not have fired.
	time.Sleep(50 * time.Millisecond)
	flows := n.FlowCount()
	if flows != 0 {
		t.Fatalf("probe must not create a flow; got %d", flows)
	}
	if inboundCalled != 0 {
		t.Fatalf("probe must not trigger onInbound; got %d calls", inboundCalled)
	}
}

// LAN/own-network ACC clients send a 7-byte probe with byte 4 = 0x01
// instead of the 0x00 that external clients send (captured 2026-05-23 at
// /tmp/accrecon/wake5.pcap during operator's own server-browser search).
// The classifier must treat both as pings — otherwise a paused server
// hosted on the operator's own LAN wakes from every search refresh.
func TestNATBrowserPingFlagByteVariantsAllFiltered(t *testing.T) {
	up := startEcho(t)
	inboundCalled := 0
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() { inboundCalled++ }, 5*time.Second)
	if err := n.Start(); err != nil {
		t.Fatal(err)
	}
	defer n.Close()

	_, portStr, _ := net.SplitHostPort(n.LocalAddr())
	portNum, _ := net.LookupPort("udp", portStr)
	portLo := byte(portNum & 0xff)
	portHi := byte((portNum >> 8) & 0xff)

	for _, flag := range []byte{0x00, 0x01, 0x7f, 0xff} {
		probe := []byte{0x17, 0xa8, 0xa3, 0x5f, flag, portLo, portHi}
		c, _ := net.Dial("udp", n.LocalAddr())
		_ = c.SetReadDeadline(time.Now().Add(time.Second))
		c.Write(probe)
		rx := make([]byte, 32)
		k, err := c.Read(rx)
		if err != nil || string(rx[:k]) != string(probe) {
			c.Close()
			t.Fatalf("flag=0x%02x: echo mismatch (err=%v)", flag, err)
		}
		c.Close()
	}
	// 100 ms is plenty for any spurious upstream/forward path to log.
	time.Sleep(100 * time.Millisecond)
	if got := n.FlowCount(); got != 0 {
		t.Fatalf("probes must not create flows; got %d", got)
	}
	if inboundCalled != 0 {
		t.Fatalf("probes must not trigger OnInbound; got %d calls", inboundCalled)
	}
}

// A real (non-probe) UDP datagram must still wake + forward.
func TestNATNonProbeStillWakesAndForwards(t *testing.T) {
	up := startEcho(t)
	inboundCalled := 0
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() { inboundCalled++ }, 5*time.Second)
	if err := n.Start(); err != nil {
		t.Fatal(err)
	}
	defer n.Close()

	c, _ := net.Dial("udp", n.LocalAddr())
	defer c.Close()
	c.Write([]byte("real-game-traffic-payload-12345"))
	c.SetReadDeadline(time.Now().Add(time.Second))
	rx := make([]byte, 64)
	k, _ := c.Read(rx)
	if string(rx[:k]) != "real-game-traffic-payload-12345" {
		t.Fatalf("forward failed: got %q", string(rx[:k]))
	}
	if inboundCalled == 0 {
		t.Fatal("non-probe must trigger onInbound (wake)")
	}
}

func TestNATEviction(t *testing.T) {
	up := startEcho(t)
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() {}, 100*time.Millisecond)
	n.Start()
	defer n.Close()
	c, _ := net.Dial("udp", n.LocalAddr())
	c.Write([]byte("x"))
	c.Close()
	time.Sleep(50 * time.Millisecond)
	have := n.FlowCount()
	if have == 0 {
		t.Fatal("flow should exist before idle")
	}
	time.Sleep(300 * time.Millisecond)
	have = n.FlowCount()
	if have != 0 {
		t.Fatalf("flow not evicted: %d", have)
	}
}
