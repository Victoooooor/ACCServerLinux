// SPDX-License-Identifier: Apache-2.0
//
// Implementation of acc::ws::InstanceEventBus. See header for design notes.

#include "ws/event_bus.hpp"

#include <trantor/utils/Logger.h>

#include <algorithm>
#include <exception>
#include <utility>

namespace acc::ws {

InstanceEventBus::InstanceEventBus(std::size_t capacity)
    : capacity_{capacity == 0 ? 1u : capacity}
{
    // Pre-allocate the ring once so publish() never reallocates. We size
    // exactly to capacity_ — the ring grows up to that size, then we wrap.
    ring_.reserve(capacity_);
}

std::uint64_t InstanceEventBus::publish(log::LogEvent event, std::int64_t tsMs)
{
    // Keep one copy for dispatch; the original moves into the ring under
    // the lock. Two reasons we don't dispatch the ring's reference:
    //   1. We want to release the lock before invoking user callbacks,
    //      so a slow subscriber doesn't stall subsequent publishes.
    //   2. The ring entry can be overwritten by a later publish() before
    //      a slow handler dereferences it; a local copy makes that safe.
    // LogEvent is a std::variant of cheap POD-ish payloads so the copy is
    // a few words at most — well under the cost of the syscalls we're
    // about to do.
    const TimedEvent forDispatch{event, tsMs};

    std::vector<EventHandler> snapshot;
    std::uint64_t             id = 0;
    {
        std::lock_guard lock{mu_};

        // Ring insert: grow until capacity_, then overwrite oldest.
        if (ring_.size() < capacity_) {
            ring_.push_back(TimedEvent{std::move(event), tsMs});
        } else {
            ring_[head_] = TimedEvent{std::move(event), tsMs};
        }
        head_ = (head_ + 1) % capacity_;
        id    = ++totalPublished_;

        snapshot.reserve(subs_.size());
        for (const auto& [_, h] : subs_) {
            snapshot.push_back(h);
        }
    }

    // Dispatch outside the lock so a slow handler doesn't stall later
    // publishes. Each handler is sandboxed in a try/catch — a misbehaving
    // subscriber cannot break the bus, by spec.
    for (const auto& h : snapshot) {
        try {
            h(forDispatch);
        } catch (const std::exception& ex) {
            LOG_WARN << "event bus subscriber threw: " << ex.what();
        } catch (...) {
            LOG_WARN << "event bus subscriber threw non-std exception";
        }
    }
    return id;
}

SubscriptionId InstanceEventBus::subscribe(EventHandler handler)
{
    std::lock_guard lock{mu_};
    const SubscriptionId id = nextId_++;
    subs_.emplace(id, std::move(handler));
    return id;
}

void InstanceEventBus::unsubscribe(SubscriptionId id)
{
    std::lock_guard lock{mu_};
    subs_.erase(id);
}

std::size_t InstanceEventBus::physIndex(std::size_t logicalFromOldest) const noexcept
{
    // Oldest entry sits at `head_` when the buffer is full (head_ is the
    // *next write* slot, i.e. the position currently holding the oldest).
    // When the buffer isn't yet full, the oldest is at index 0.
    if (ring_.size() < capacity_) {
        return logicalFromOldest;
    }
    return (head_ + logicalFromOldest) % capacity_;
}

std::vector<TimedEvent> InstanceEventBus::recent(int n) const
{
    if (n <= 0) return {};

    std::lock_guard lock{mu_};
    const std::size_t avail = ring_.size();
    const std::size_t take  = std::min<std::size_t>(avail,
                                                    static_cast<std::size_t>(n));

    std::vector<TimedEvent> out;
    out.reserve(take);

    // We want the last `take` events in chronological order. The newest
    // event is at logical index (avail - 1); the slice we want is
    // [avail - take, avail).
    const std::size_t startLogical = avail - take;
    for (std::size_t i = 0; i < take; ++i) {
        out.push_back(ring_[physIndex(startLogical + i)]);
    }
    return out;
}

void InstanceEventBus::clear() noexcept
{
    std::lock_guard lock{mu_};
    ring_.clear();
    head_ = 0;
    subs_.clear();
    // We deliberately do NOT reset totalPublished_ — an event id stays
    // unique across the bus lifetime so callers reasoning about replay
    // never see a reused id.
}

std::size_t InstanceEventBus::subscriberCount() const
{
    std::lock_guard lock{mu_};
    return subs_.size();
}

std::size_t InstanceEventBus::bufferedCount() const
{
    std::lock_guard lock{mu_};
    return ring_.size();
}

std::uint64_t InstanceEventBus::totalPublished() const
{
    std::lock_guard lock{mu_};
    return totalPublished_;
}

}  // namespace acc::ws
