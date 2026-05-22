package main

import (
	"net/http"
	"sync"
	"time"
)

// httpClient is used for all controller callbacks. A 5-second timeout prevents
// a slow controller from blocking goroutines indefinitely.
var httpClient = &http.Client{Timeout: 5 * time.Second}

type Control struct {
	wakeURL, pauseURL, token string
	debounce, idle           time.Duration
	mu                       sync.Mutex
	lastInbound              time.Time
	lastWake                 time.Time
	paused                   bool // our belief; pause/wake are idempotent on the controller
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

func (c *Control) OnInbound() {
	now := time.Now()
	c.mu.Lock()
	c.lastInbound = now
	fire := c.paused && now.Sub(c.lastWake) > c.debounce
	if fire {
		c.lastWake = now
		c.paused = false
	}
	c.mu.Unlock()
	// Fire asynchronously so the UDP read loop is not blocked by the HTTP call.
	// The fire decision is already committed under the lock above; no duplicate fires.
	if fire {
		go c.post(c.wakeURL) // first packet may be lost during unpause; ACC client retransmits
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
			if idleNow {
				c.paused = true
			}
			c.mu.Unlock()
			// Fire asynchronously — same reasoning as OnInbound above.
			if idleNow {
				go c.post(c.pauseURL)
			}
		}
	}
}
