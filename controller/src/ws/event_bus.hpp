// SPDX-License-Identifier: Apache-2.0
//
// Per-instance event bus — bounded ring buffer + fanout pub/sub.
//
// Each ACC instance has one InstanceEventBus that fans LogEvent values out to
// any number of subscribed WebSocket connections (and also archives the most
// recent N events for backfill on subscribe).
//
// Design choices:
//   * `std::mutex` guards both the subscriber map and the ring buffer. Writes
//     from the LogTailer (one publisher per bus) and reads from subscribers
//     (any number) cross the lock. Both operations are O(subscribers); we do
//     them under a single lock to keep the invariant "if you subscribe at
//     time T, you see every event published after T and you also got the
//     ring-buffer snapshot taken at T" — no torn views.
//   * Ring buffer is a fixed-size circular `std::vector<LogEvent>` indexed by
//     a monotonic write counter. Oldest events drop silently when full —
//     publishers never block, never throw, never allocate. This matches the
//     backpressure policy in docs/architecture.md ("ring buffer never blocks
//     publishers").
//   * Subscribers receive events via callback under the lock. A misbehaving
//     subscriber (throws / blocks) cannot break the bus: we catch and log
//     anything thrown, and the lock holder is the publisher thread alone
//     (one tailer per bus), so a slow subscriber only delays its peers
//     within the same publish() call, not future publishes (publishes are
//     serialised by virtue of the single-publisher rule). To keep that
//     contract strict, the callback should be lightweight — push the event
//     onto a per-connection outbound queue and return.
//
// Why not std::shared_mutex? Two reasons:
//   1. publish() is the hot path AND a writer (it mutates the ring buffer)
//      so the read-mostly assumption doesn't hold.
//   2. The subscriber map is mutated rarely; the cost of the heavier
//     shared_mutex isn't worth its benefit in this access pattern.

#pragma once

#include "log/events.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace acc::ws {

// Opaque identifier returned by subscribe() that the caller stores and
// later hands back to unsubscribe(). We use an integer rather than a
// pointer-to-callback so the consumer can keep just an int in its WS
// connection state — no risk of dangling captures.
using SubscriptionId = std::uint64_t;

// A parsed event paired with its source timestamp. `tsMs` is the event's
// real time in unix epoch milliseconds — the timestamp Docker stamped on the
// log line (from `logs?timestamps=1`), NOT the moment we published or a
// client connected. Carrying it through the bus is what lets the UI show a
// log line's true time on both live delivery and backfill/replay (otherwise
// re-streaming a backlog after a controller restart re-stamps old lines as
// "now"). `tsMs == 0` means "unknown" — the WS layer falls back to wall-clock.
struct TimedEvent {
    log::LogEvent event;
    std::int64_t  tsMs{0};
};

// Subscriber callback. Invoked under the bus mutex on the publisher's
// thread; must be cheap. The handler is allowed to throw — we catch and
// log to keep publish() side-effect-only.
using EventHandler = std::function<void(const TimedEvent&)>;

class InstanceEventBus {
public:
    // Default ring buffer capacity. 1000 events comfortably covers the
    // typical UI backfill (last 100) plus a generous replay window for
    // a freshly-connecting client. Configurable via the ctor for tests.
    static constexpr std::size_t kDefaultCapacity = 1000;

    explicit InstanceEventBus(std::size_t capacity = kDefaultCapacity);

    InstanceEventBus(const InstanceEventBus&)            = delete;
    InstanceEventBus& operator=(const InstanceEventBus&) = delete;
    InstanceEventBus(InstanceEventBus&&)                 = delete;
    InstanceEventBus& operator=(InstanceEventBus&&)      = delete;

    ~InstanceEventBus() = default;

    // Append `event` (with its source timestamp `tsMs`, unix epoch millis;
    // 0 == unknown) to the ring buffer (dropping the oldest if full) and
    // invoke every subscriber's handler. Returns the total count of events
    // ever published (which doubles as a monotonically increasing event id
    // callers can persist if they want replay-since).
    std::uint64_t publish(log::LogEvent event, std::int64_t tsMs = 0);

    // Register a subscriber. Returns a token the caller passes to
    // unsubscribe() later. Token is unique across the lifetime of this
    // bus instance.
    SubscriptionId subscribe(EventHandler handler);

    // Remove a previously-registered subscriber. Idempotent — a no-op if
    // the id is unknown (e.g. because remove() ran first).
    void unsubscribe(SubscriptionId id);

    // Return up to `n` most recent events in chronological order (oldest
    // first). If fewer than `n` events have been published, returns all
    // of them. Negative `n` is treated as 0.
    [[nodiscard]] std::vector<TimedEvent> recent(int n) const;

    // Signals every subscriber that the bus is going away (e.g. on
    // remove()) by calling handlers with each remaining recent event a
    // shutdown sentinel is NOT modelled — connections should observe
    // their unsubscribe() callsite + the parent registry's remove().
    // Provided so the caller can drain final events before teardown if
    // it wants.
    void clear() noexcept;

    // Introspection (test surface).
    [[nodiscard]] std::size_t subscriberCount() const;
    [[nodiscard]] std::size_t bufferedCount()   const;
    [[nodiscard]] std::size_t capacity()        const noexcept { return capacity_; }
    [[nodiscard]] std::uint64_t totalPublished() const;

private:
    // Convert a logical "index from the oldest item" into the physical
    // vector index. `mu_` must be held by the caller.
    [[nodiscard]] std::size_t physIndex(std::size_t logicalFromOldest) const noexcept;

    mutable std::mutex                            mu_;
    const std::size_t                             capacity_;
    std::vector<TimedEvent>                       ring_;          // fixed-size; reserved upfront
    std::size_t                                   head_{0};       // next write slot
    std::uint64_t                                 totalPublished_{0};
    SubscriptionId                                nextId_{1};
    std::unordered_map<SubscriptionId, EventHandler> subs_;
};

}  // namespace acc::ws
