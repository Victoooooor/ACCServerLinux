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

func TestNATEviction(t *testing.T) {
	up := startEcho(t)
	n := NewUDPNAT("127.0.0.1:0", up.String(), func() {}, 100*time.Millisecond)
	n.Start()
	defer n.Close()
	c, _ := net.Dial("udp", n.LocalAddr())
	c.Write([]byte("x"))
	c.Close()
	time.Sleep(50 * time.Millisecond)
	n.mu.Lock()
	have := len(n.flows)
	n.mu.Unlock()
	if have == 0 {
		t.Fatal("flow should exist before idle")
	}
	time.Sleep(300 * time.Millisecond)
	n.mu.Lock()
	have = len(n.flows)
	n.mu.Unlock()
	if have != 0 {
		t.Fatalf("flow not evicted: %d", have)
	}
}
