package main

import (
	"net/http"
	"sync"
	"time"
)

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
	return &Control{wakeURL: wakeURL, pauseURL: pauseURL, token: token,
		debounce: debounce, idle: idle, paused: true, quit: make(chan struct{})}
}

func (c *Control) post(url string) {
	if url == "" { return }
	req, _ := http.NewRequest("POST", url, nil)
	if c.token != "" { req.Header.Set("X-Lazytainer-Token", c.token) }
	if resp, err := http.DefaultClient.Do(req); err == nil { resp.Body.Close() }
}

func (c *Control) OnInbound() {
	now := time.Now()
	c.mu.Lock()
	c.lastInbound = now
	fire := c.paused && now.Sub(c.lastWake) > c.debounce
	if fire { c.lastWake = now; c.paused = false }
	c.mu.Unlock()
	if fire { c.post(c.wakeURL) } // first packet may be lost during unpause; ACC client retransmits
}

func (c *Control) Start() { go c.loop() }
func (c *Control) Stop()  { close(c.quit) }

func (c *Control) loop() {
	t := time.NewTicker(c.idle / 3)
	defer t.Stop()
	for {
		select {
		case <-c.quit:
			return
		case <-t.C:
			c.mu.Lock()
			idleNow := !c.paused && time.Since(c.lastInbound) > c.idle
			if idleNow { c.paused = true }
			c.mu.Unlock()
			if idleNow { c.post(c.pauseURL) }
		}
	}
}
