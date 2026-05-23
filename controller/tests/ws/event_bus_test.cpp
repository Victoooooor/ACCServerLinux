// SPDX-License-Identifier: Apache-2.0
//
// Tests for InstanceEventBus. Pure-Drogon-free — operates on the
// LogEvent variant directly. We use ChatEvent as the "payload" type
// because it's the easiest to identify uniquely in assertions.

#include "ws/event_bus.hpp"

#include "log/events.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace acc::ws;
using acc::log::ChatEvent;
using acc::log::LogEvent;

namespace {

// Convenience: build a unique chat event whose driverName encodes a
// sequence number so assertion failures are readable.
LogEvent chat(int seq, std::string msg = {})
{
    ChatEvent c{};
    c.driverName = "driver-" + std::to_string(seq);
    c.message    = std::move(msg);
    return c;
}

// Extract the sequence number from a chat event the test built above.
int seqOf(const LogEvent& ev)
{
    const auto& c = std::get<ChatEvent>(ev);
    // driverName is "driver-<N>"; everything after the dash is the seq.
    const auto dash = c.driverName.find('-');
    return std::stoi(c.driverName.substr(dash + 1));
}

// Overload so subscribe handlers + recent() (which now carry TimedEvent) read
// the same way — the bus pairs each event with its source timestamp.
int seqOf(const TimedEvent& te) { return seqOf(te.event); }

}  // namespace

// ---------- publish / subscribe basics -----------------------------------

TEST(EventBusTest, PublishWithoutSubscribersIsNoOp)
{
    InstanceEventBus bus{16};
    EXPECT_EQ(bus.publish(chat(1)), 1u);
    EXPECT_EQ(bus.bufferedCount(), 1u);
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(EventBusTest, SingleSubscriberReceivesEvent)
{
    InstanceEventBus       bus{16};
    std::vector<int>       got;
    const auto id = bus.subscribe([&](const TimedEvent& ev) {
        got.push_back(seqOf(ev));
    });
    EXPECT_GT(id, 0u);
    bus.publish(chat(42));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0], 42);
}

TEST(EventBusTest, MultipleSubscribersAllReceiveSameEvent)
{
    InstanceEventBus       bus{16};
    std::vector<int>       gotA;
    std::vector<int>       gotB;
    std::vector<int>       gotC;
    bus.subscribe([&](const TimedEvent& ev) { gotA.push_back(seqOf(ev)); });
    bus.subscribe([&](const TimedEvent& ev) { gotB.push_back(seqOf(ev)); });
    bus.subscribe([&](const TimedEvent& ev) { gotC.push_back(seqOf(ev)); });
    bus.publish(chat(7));
    EXPECT_EQ(gotA, std::vector<int>{7});
    EXPECT_EQ(gotB, std::vector<int>{7});
    EXPECT_EQ(gotC, std::vector<int>{7});
    EXPECT_EQ(bus.subscriberCount(), 3u);
}

TEST(EventBusTest, UnsubscribeStopsReceiving)
{
    InstanceEventBus       bus{16};
    std::vector<int>       got;
    const auto id = bus.subscribe([&](const TimedEvent& ev) {
        got.push_back(seqOf(ev));
    });
    bus.publish(chat(1));
    bus.unsubscribe(id);
    bus.publish(chat(2));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0], 1);
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(EventBusTest, UnsubscribeUnknownIdIsNoOp)
{
    InstanceEventBus bus{16};
    bus.unsubscribe(99999);   // should not throw / not crash
    SUCCEED();
}

// ---------- recent(n) -----------------------------------------------------

TEST(EventBusTest, RecentReturnsChronologicalOrder)
{
    InstanceEventBus bus{16};
    for (int i = 1; i <= 5; ++i) bus.publish(chat(i));
    const auto out = bus.recent(10);
    ASSERT_EQ(out.size(), 5u);
    for (int i = 0; i < 5; ++i) EXPECT_EQ(seqOf(out[static_cast<size_t>(i)]), i + 1);
}

TEST(EventBusTest, RecentNCapsAtAvailable)
{
    InstanceEventBus bus{16};
    bus.publish(chat(1));
    bus.publish(chat(2));
    const auto out = bus.recent(100);
    EXPECT_EQ(out.size(), 2u);
}

TEST(EventBusTest, RecentReturnsLastN)
{
    InstanceEventBus bus{16};
    for (int i = 1; i <= 10; ++i) bus.publish(chat(i));
    const auto out = bus.recent(3);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(seqOf(out[0]), 8);
    EXPECT_EQ(seqOf(out[1]), 9);
    EXPECT_EQ(seqOf(out[2]), 10);
}

TEST(EventBusTest, RecentZeroOrNegativeReturnsEmpty)
{
    InstanceEventBus bus{16};
    bus.publish(chat(1));
    EXPECT_TRUE(bus.recent(0).empty());
    EXPECT_TRUE(bus.recent(-5).empty());
}

// ---------- ring buffer overflow -----------------------------------------

TEST(EventBusTest, RingBufferDropsOldestWhenFull)
{
    InstanceEventBus bus{4};
    for (int i = 1; i <= 7; ++i) bus.publish(chat(i));
    EXPECT_EQ(bus.bufferedCount(), 4u);
    // Newest 4: seq 4,5,6,7
    const auto out = bus.recent(4);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(seqOf(out[0]), 4);
    EXPECT_EQ(seqOf(out[1]), 5);
    EXPECT_EQ(seqOf(out[2]), 6);
    EXPECT_EQ(seqOf(out[3]), 7);
}

TEST(EventBusTest, TotalPublishedSurvivesOverflow)
{
    InstanceEventBus bus{4};
    for (int i = 1; i <= 100; ++i) bus.publish(chat(i));
    EXPECT_EQ(bus.totalPublished(), 100u);
}

TEST(EventBusTest, ZeroCapacityClampsToOne)
{
    // Defensive: a 0-capacity ring would be a div-by-zero on wrap. The
    // ctor clamps to 1.
    InstanceEventBus bus{0};
    bus.publish(chat(1));
    bus.publish(chat(2));
    EXPECT_EQ(bus.bufferedCount(), 1u);
    const auto out = bus.recent(1);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(seqOf(out[0]), 2);
}

// ---------- backpressure / misbehaving subscribers -----------------------

TEST(EventBusTest, ThrowingSubscriberDoesNotBreakOthers)
{
    InstanceEventBus bus{8};
    std::vector<int> good;
    bus.subscribe([](const TimedEvent&) {
        throw std::runtime_error("subscriber boom");
    });
    bus.subscribe([&](const TimedEvent& ev) { good.push_back(seqOf(ev)); });

    bus.publish(chat(1));
    bus.publish(chat(2));
    ASSERT_EQ(good.size(), 2u);
    EXPECT_EQ(good[0], 1);
    EXPECT_EQ(good[1], 2);
    EXPECT_EQ(bus.bufferedCount(), 2u);  // ring writes happened
}

TEST(EventBusTest, SlowSubscriberDoesNotBlockPublishesPastIt)
{
    // We verify the property that publish() doesn't deadlock or lose
    // events even when a subscriber holds the dispatch thread. The
    // "slow" handler busy-waits briefly per event; total publish count
    // must still match.
    InstanceEventBus      bus{8};
    std::atomic<int>      slowSeen{0};
    std::atomic<int>      fastSeen{0};
    bus.subscribe([&](const TimedEvent&) {
        // Simulate slow processing.
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        ++slowSeen;
    });
    bus.subscribe([&](const TimedEvent&) { ++fastSeen; });

    for (int i = 1; i <= 4; ++i) bus.publish(chat(i));
    EXPECT_EQ(slowSeen.load(), 4);
    EXPECT_EQ(fastSeen.load(), 4);
}

// ---------- clear / capacity introspection -------------------------------

TEST(EventBusTest, ClearResetsBufferAndSubscribers)
{
    InstanceEventBus bus{8};
    bus.publish(chat(1));
    bus.subscribe([](const TimedEvent&) {});
    EXPECT_EQ(bus.bufferedCount(), 1u);
    EXPECT_EQ(bus.subscriberCount(), 1u);
    bus.clear();
    EXPECT_EQ(bus.bufferedCount(), 0u);
    EXPECT_EQ(bus.subscriberCount(), 0u);
    // totalPublished_ is preserved.
    EXPECT_EQ(bus.totalPublished(), 1u);
}

TEST(EventBusTest, CapacityIsReportedAndDefaulted)
{
    InstanceEventBus a{};   // default capacity
    EXPECT_EQ(a.capacity(), InstanceEventBus::kDefaultCapacity);
    InstanceEventBus b{32};
    EXPECT_EQ(b.capacity(), 32u);
}

// ---------- multi-threaded publish safety --------------------------------

TEST(EventBusTest, ConcurrentPublishersAreSerialised)
{
    // The bus claims thread-safety. We publish from multiple threads
    // concurrently and verify no events are lost and totalPublished
    // matches the sum across publishers.
    constexpr int    kThreads        = 4;
    constexpr int    kPerThread      = 200;
    InstanceEventBus bus{kThreads * kPerThread + 16};
    std::atomic<int> seen{0};
    bus.subscribe([&](const TimedEvent&) { ++seen; });

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < kPerThread; ++i) {
                bus.publish(chat(t * kPerThread + i));
            }
        });
    }
    for (auto& th : threads) th.join();

    EXPECT_EQ(seen.load(), kThreads * kPerThread);
    EXPECT_EQ(bus.totalPublished(),
              static_cast<std::uint64_t>(kThreads * kPerThread));
    EXPECT_EQ(bus.bufferedCount(),
              static_cast<std::size_t>(kThreads * kPerThread));
}
