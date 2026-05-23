// SPDX-License-Identifier: Apache-2.0
//
// Tests for BusRegistry. Verifies the get/create + remove semantics and
// that subscribers holding a reference to a removed bus still see the
// expected (empty + no callbacks) state.

#include "ws/bus_registry.hpp"

#include "log/events.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using namespace acc::ws;
using acc::log::ChatEvent;
using acc::log::LogEvent;

namespace {

LogEvent chat(int seq)
{
    ChatEvent c{};
    c.driverName = "driver-" + std::to_string(seq);
    return c;
}

}  // namespace

TEST(BusRegistryTest, GetOrCreateReturnsSameBusForSameId)
{
    BusRegistry r;
    auto a = r.getOrCreate("inst-1");
    auto b = r.getOrCreate("inst-1");
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a.get(), b.get());
    EXPECT_EQ(r.size(), 1u);
}

TEST(BusRegistryTest, GetReturnsNullForMiss)
{
    BusRegistry r;
    EXPECT_EQ(r.get("nope"), nullptr);
}

TEST(BusRegistryTest, DifferentIdsYieldDifferentBuses)
{
    BusRegistry r;
    auto a = r.getOrCreate("inst-1");
    auto b = r.getOrCreate("inst-2");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_NE(a.get(), b.get());
    EXPECT_EQ(r.size(), 2u);
}

TEST(BusRegistryTest, RemoveDropsBusFromRegistry)
{
    BusRegistry r;
    auto a = r.getOrCreate("inst-1");
    EXPECT_TRUE(r.contains("inst-1"));
    EXPECT_TRUE(r.remove("inst-1"));
    EXPECT_FALSE(r.contains("inst-1"));
    EXPECT_FALSE(r.remove("inst-1"));   // idempotent
    EXPECT_EQ(r.size(), 0u);
}

TEST(BusRegistryTest, RemoveClearsExistingBuffer)
{
    BusRegistry r;
    auto a = r.getOrCreate("inst-1");
    a->publish(chat(1));
    a->publish(chat(2));
    EXPECT_EQ(a->bufferedCount(), 2u);
    r.remove("inst-1");
    // The shared_ptr is still alive (we hold one); buffer was cleared.
    EXPECT_EQ(a->bufferedCount(), 0u);
}

TEST(BusRegistryTest, RemoveSilencesExistingSubscribers)
{
    // Production contract: remove() unhooks every subscriber. A WS
    // controller's unsubscribe() called later from handleConnectionClosed
    // is a safe no-op on the already-empty subscriber map. New events
    // published via a still-held shared_ptr don't reach the old handler.
    BusRegistry r;
    auto a = r.getOrCreate("inst-1");
    int  seen = 0;
    (void)a->subscribe([&](const TimedEvent&) { ++seen; });
    r.remove("inst-1");
    a->publish(chat(99));
    EXPECT_EQ(seen, 0);
    EXPECT_EQ(a->subscriberCount(), 0u);
}

TEST(BusRegistryTest, BusOutlivesRemoveForSharedPtrHolders)
{
    // The shared_ptr stays valid (no UAF) after remove() — only the
    // registry's reference is dropped + the bus's internal state is
    // cleared. New subscribers / new publishes still work on the
    // detached instance.
    BusRegistry r;
    auto a = r.getOrCreate("inst-1");
    r.remove("inst-1");

    int seen = 0;
    (void)a->subscribe([&](const TimedEvent&) { ++seen; });
    a->publish(chat(1));
    EXPECT_EQ(seen, 1);
}

TEST(BusRegistryTest, IdsReturnsAllKeys)
{
    BusRegistry r;
    (void)r.getOrCreate("a");
    (void)r.getOrCreate("b");
    (void)r.getOrCreate("c");
    auto ids = r.ids();
    std::sort(ids.begin(), ids.end());
    EXPECT_EQ(ids, (std::vector<std::string>{"a", "b", "c"}));
}

TEST(BusRegistryTest, CustomCapacityFlowsThrough)
{
    BusRegistry r;
    auto a = r.getOrCreate("inst-1", /*capacity=*/8);
    EXPECT_EQ(a->capacity(), 8u);
    // Re-call with different capacity: existing bus is returned unchanged.
    auto b = r.getOrCreate("inst-1", /*capacity=*/123);
    EXPECT_EQ(b->capacity(), 8u);
    EXPECT_EQ(a.get(), b.get());
}
