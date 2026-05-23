package main

import (
	"log"
	"os"
	"strconv"
	"time"
)

func env(k, def string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return def
}
func envd(k string, def time.Duration) time.Duration {
	if v := os.Getenv(k); v != "" {
		if s, err := strconv.Atoi(v); err == nil {
			return time.Duration(s) * time.Second
		}
	}
	return def
}

func main() {
	upHost := env("PROXY_UPSTREAM_HOST", "") // e.g. acc-instance-<uuid> (Docker DNS)
	udpL := env("PROXY_LISTEN_UDP", "")      // "9231"
	tcpL := env("PROXY_LISTEN_TCP", "")      // "9232"
	udpU := env("PROXY_UPSTREAM_UDP", udpL)
	tcpU := env("PROXY_UPSTREAM_TCP", tcpL)
	wakeURL := os.Getenv("LAZYTAINER_WAKE_CALLBACK_URL")
	pauseURL := os.Getenv("LAZYTAINER_PAUSE_CALLBACK_URL")
	token := os.Getenv("LAZYTAINER_CALLBACK_TOKEN")
	idle := envd("PROXY_IDLE_TIMEOUT", 1800*time.Second)
	flowIdle := envd("PROXY_FLOW_IDLE", 120*time.Second)

	if upHost == "" {
		log.Fatal("PROXY_UPSTREAM_HOST required")
	}
	ctl := NewControl(wakeURL, pauseURL, token, 5*time.Second, idle)
	ctl.Start()

	// Optional: lobby-session keepalive. When KUNOS_RELAY_LISTEN is set, the
	// instance container's iptables redirects accServer's outbound TCP to
	// `131.153.158.178:909` here. We pass through bytes when accServer is
	// running and emit the static heartbeat ourselves while it's paused, so
	// the registered server stays listed without faking registration. Default
	// upstream is the production Kunos endpoint; override only for tests.
	relayListen := env("KUNOS_RELAY_LISTEN", "") // e.g. "0.0.0.0:9090"
	if relayListen != "" {
		upstream := env("KUNOS_UPSTREAM", "131.153.158.178:909")
		hb := envd("KUNOS_HEARTBEAT_INTERVAL", 30*time.Second)
		relay := NewKunosRelay(relayListen, upstream, hb)
		// Security: the relay opens an MITM path into the ACC server's Kunos
		// session, so we only accept TCP from the one container expected to
		// reach it — the netholder (when keepalive overlay is on) or the
		// instance container otherwise. PROXY_UPSTREAM_HOST is the same env
		// the wake-proxy already uses to dial replies upstream, so reusing it
		// here keeps the trust set consistent with the data path.
		// Empty allowedPeerHost = test mode (accept any).
		if upHost != "" {
			relay.SetAllowedPeerHost(upHost)
		}
		if err := relay.Start(); err != nil {
			log.Fatalf("kunos-relay: %v", err)
		}
		ctl.SetRelay(relay)
		log.Printf("kunos-relay %s -> %s (heartbeat %s, allowed peer %q)",
			relayListen, upstream, hb, upHost)
	}

	// Optional: controller-driven pause/wake HTTP server. Lets a controller-
	// initiated /pause (UI button) engage the relay's keepalive heartbeat too —
	// not just the wake-proxy's own autonomous idle decision. Token-gated by
	// WAKE_PROXY_CONTROL_TOKEN (distinct from LAZYTAINER_CALLBACK_TOKEN to
	// close the confused-deputy described in security review N5). Falls back
	// to LAZYTAINER_CALLBACK_TOKEN if the dedicated control token is unset
	// — keeps legacy single-token deployments working until they recreate
	// their instances and pick up the second token via the next migration.
	ctrlListen := env("WAKE_PROXY_CONTROL_LISTEN", "") // e.g. "0.0.0.0:9091"
	if ctrlListen != "" {
		ctrlToken := env("WAKE_PROXY_CONTROL_TOKEN", token)
		if ctrlToken == "" {
			log.Fatalf("control-http: WAKE_PROXY_CONTROL_LISTEN set but no token (WAKE_PROXY_CONTROL_TOKEN or LAZYTAINER_CALLBACK_TOKEN) — refusing to start an unauthenticated control endpoint")
		}
		s := newControlHTTP(ctrlListen, ctrlToken, ctl)
		if err := s.Start(); err != nil {
			log.Fatalf("control-http: %v", err)
		}
		log.Printf("control-http listening on %s (split-token=%v)",
			ctrlListen, ctrlToken != token)
	}

	if udpL != "" {
		n := NewUDPNAT("0.0.0.0:"+udpL, upHost+":"+udpU, ctl.OnInbound, flowIdle)
		if err := n.Start(); err != nil {
			log.Fatalf("udp: %v", err)
		}
		log.Printf("udp %s -> %s:%s", udpL, upHost, udpU)
	}
	if tcpL != "" {
		p := NewTCPProxy("0.0.0.0:"+tcpL, upHost+":"+tcpU, ctl.OnInbound)
		if err := p.Start(); err != nil {
			log.Fatalf("tcp: %v", err)
		}
		log.Printf("tcp %s -> %s:%s", tcpL, upHost, tcpU)
	}
	select {} // run forever
}
