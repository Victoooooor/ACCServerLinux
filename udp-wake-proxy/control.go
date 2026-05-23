package main

import (
	"net/http"
	"sync"
	"time"
)

// httpClient is used for all controller callbacks. A 5-second timeout prevents
// a slow controller from blocking goroutines indefinitely.
var httpClient = &http.Client{Timeout: 5 * time.Second}

// LobbyKeepalive is the subset of KunosRelay that Control needs, expressed as
// an interface so tests can inject a counting fake and so the relay field can
// be nil in non-relay configurations without sprinkling nil checks.
type LobbyKeepalive interface {
	Pause()
	Wake()
}

type Control struct {
	wakeURL, pauseURL, token string
	debounce, idle           time.Duration
	mu                       sync.Mutex
	lastInbound              time.Time
	lastWake                 time.Time
	paused                   bool           // our belief; pause/wake are idempotent on the controller
	relay                    LobbyKeepalive // optional — sustains the Kunos session while paused
	quit                     chan struct{}
}

func NewControl(wakeURL, pauseURL, token string, debounce, idle time.Duration) *Control {
	// Initial belief: the instance is RUNNING. The controller starts ACC
	// instances in the running state (create -> start -> docker running), so
	// the proxy's job from boot is to PAUSE it once idle, not to wake it. If
	// we started with paused=true (the old lazytainer "starts asleep" model),
	// the idle loop's `!c.paused` guard would never fire for an instance that
	// never receives a packet — it would run forever. We also seed lastInbound
	// to now so the idle countdown starts at boot rather than at the zero time
	// (which would pause on the first tick).
	return &Control{wakeURL: wakeURL, pauseURL: pauseURL, token: token,
		debounce: debounce, idle: idle, paused: false,
		lastInbound: time.Now(), quit: make(chan struct{})}
}

func (c *Control) post(url string) {
	if url == "" {
		return
	}
	req, _ := http.NewRequest("POST", url, nil)
	if c.token != "" {
		req.Header.Set("X-Lazytainer-Token", c.token)
	}
	// Callbacks are assumed idempotent; if a POST fails the controller will
	// self-heal on the next idle cycle (pause) or next inbound packet (wake).
	if resp, err := httpClient.Do(req); err == nil {
		resp.Body.Close()
	}
}

// SetRelay attaches an optional LobbyKeepalive that Pause/Wake transitions
// will drive in lockstep with the controller HTTP callbacks. Pass nil to
// disable. Intended for one-shot wiring at startup — not safe to call
// concurrently with active OnInbound or loop ticks.
func (c *Control) SetRelay(r LobbyKeepalive) {
	c.mu.Lock()
	c.relay = r
	c.mu.Unlock()
}

func (c *Control) OnInbound() {
	now := time.Now()
	c.mu.Lock()
	c.lastInbound = now
	fire := c.paused && now.Sub(c.lastWake) > c.debounce
	relay := c.relay
	if fire {
		c.lastWake = now
		c.paused = false
	}
	c.mu.Unlock()
	// Fire asynchronously so the UDP read loop is not blocked by the HTTP call.
	// The fire decision is already committed under the lock above; no duplicate fires.
	if fire {
		// Wake the relay BEFORE the controller call so the upstream->client
		// forwarder stops dropping bytes the moment accServer resumes (kernel
		// SIGCONT delivery races the HTTP roundtrip; flipping our flag first
		// guarantees we never drop a post-wake byte).
		if relay != nil {
			relay.Wake()
		}
		go c.post(c.wakeURL) // first packet may be lost during unpause; ACC client retransmits
	}
}

// ForcePause / ForceWake — explicit transitions driven by the controller's
// HTTP notifications (see control_http.go). Unlike OnInbound / loop, these
// do NOT post callbacks to the controller (the controller IS the caller);
// they only flip our internal flag and drive the relay in lockstep. Both
// are idempotent.
func (c *Control) ForcePause() {
	c.mu.Lock()
	c.paused = true
	relay := c.relay
	c.mu.Unlock()
	if relay != nil {
		relay.Pause()
	}
}

func (c *Control) ForceWake() {
	now := time.Now()
	c.mu.Lock()
	c.paused = false
	c.lastInbound = now // reset idle countdown so loop() doesn't immediately re-pause
	relay := c.relay
	c.mu.Unlock()
	if relay != nil {
		relay.Wake()
	}
}

func (c *Control) Start() { go c.loop() }
func (c *Control) Stop()  { close(c.quit) }

func (c *Control) loop() {
	// Worst-case eviction latency is up to ~1.5×idle (ticker fires at idle/3;
	// the idle check uses time.Since, so a flow is evicted on the tick after it
	// crosses the idle threshold — at most idle/3 after the threshold).
	t := time.NewTicker(c.idle / 3)
	defer t.Stop()
	for {
		select {
		case <-c.quit:
			return
		case <-t.C:
			c.mu.Lock()
			idleNow := !c.paused && time.Since(c.lastInbound) > c.idle
			relay := c.relay
			if idleNow {
				c.paused = true
			}
			c.mu.Unlock()
			// Fire asynchronously — same reasoning as OnInbound above.
			if idleNow {
				// Order: post first, then relay.Pause. Posting starts the
				// controller's `docker pause` (which freezes accServer);
				// only after that does the relay need to take over the
				// upstream socket. The reverse order would briefly have BOTH
				// accServer and the relay emitting heartbeats — harmless
				// but messy.
				pauseURL := c.pauseURL
				go func() {
					c.post(pauseURL)
					if relay != nil {
						relay.Pause()
					}
				}()
			}
		}
	}
}
