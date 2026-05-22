package main

import (
	"log"
	"os"
	"strconv"
	"time"
)

func env(k, def string) string { if v := os.Getenv(k); v != "" { return v }; return def }
func envd(k string, def time.Duration) time.Duration {
	if v := os.Getenv(k); v != "" { if s, err := strconv.Atoi(v); err == nil { return time.Duration(s) * time.Second } }
	return def
}

func main() {
	upHost := env("PROXY_UPSTREAM_HOST", "")          // e.g. acc-instance-<uuid> (Docker DNS)
	udpL := env("PROXY_LISTEN_UDP", "")                // "9231"
	tcpL := env("PROXY_LISTEN_TCP", "")                // "9232"
	udpU := env("PROXY_UPSTREAM_UDP", udpL)
	tcpU := env("PROXY_UPSTREAM_TCP", tcpL)
	wakeURL := os.Getenv("LAZYTAINER_WAKE_CALLBACK_URL")
	pauseURL := os.Getenv("LAZYTAINER_PAUSE_CALLBACK_URL")
	token := os.Getenv("LAZYTAINER_CALLBACK_TOKEN")
	idle := envd("PROXY_IDLE_TIMEOUT", 1800*time.Second)
	flowIdle := envd("PROXY_FLOW_IDLE", 120*time.Second)

	if upHost == "" { log.Fatal("PROXY_UPSTREAM_HOST required") }
	ctl := NewControl(wakeURL, pauseURL, token, 5*time.Second, idle)
	ctl.Start()

	if udpL != "" {
		n := NewUDPNAT("0.0.0.0:"+udpL, upHost+":"+udpU, ctl.OnInbound, flowIdle)
		if err := n.Start(); err != nil { log.Fatalf("udp: %v", err) }
		log.Printf("udp %s -> %s:%s", udpL, upHost, udpU)
	}
	if tcpL != "" {
		p := NewTCPProxy("0.0.0.0:"+tcpL, upHost+":"+tcpU, ctl.OnInbound)
		if err := p.Start(); err != nil { log.Fatalf("tcp: %v", err) }
		log.Printf("tcp %s -> %s:%s", tcpL, upHost, tcpU)
	}
	select {} // run forever
}
