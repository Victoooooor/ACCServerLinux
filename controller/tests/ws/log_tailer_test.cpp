// SPDX-License-Identifier: Apache-2.0
//
// Tests for LogTailer (polling model).
//
// Strategy: implement the LogStreamer interface with a scripted source (no
// real Docker client needed). Each call to fetch() pops the next scripted
// "batch" (a string body, or a thrown exception); once the script is empty
// fetch() returns "" so the tailer just keeps polling harmlessly until the
// test stops it. We drive the tailer on a real trantor EventLoop in a
// background thread (no Drogon HTTP framework — just the loop) so the
// coroutine + sleepCoro work without spinning up the controller.
//
// Why polling: drogon 1.9.x's HttpClient buffers the whole response, so
// docker-logs follow=1 never yields incrementally on a live container. The
// tailer therefore polls non-follow `logs?since=…&timestamps=1` and de-dupes
// the whole-second overlap by the per-line nanosecond timestamp.

#include "ws/log_tailer.hpp"

#include "log/events.hpp"
#include "ws/bus_registry.hpp"
#include "ws/event_bus.hpp"

#include <drogon/utils/coroutine.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/EventLoopThread.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace acc::ws;
using namespace std::chrono_literals;

namespace {

// Wait for `pred()` to return true, polling every 5ms. Fails the test (via
// ASSERT_*) if the deadline expires.
::testing::AssertionResult waitFor(std::function<bool()> pred,
                                   std::chrono::milliseconds deadline = 2000ms)
{
    const auto end = std::chrono::steady_clock::now() + deadline;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return ::testing::AssertionSuccess();
        std::this_thread::sleep_for(5ms);
    }
    if (pred()) return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure() << "predicate never became true";
}

// A scripted LogStreamer. Each fetch() pops the next batch:
//   * a string body -> returned verbatim (mirrors one docker-logs poll);
//   * a throwMsg     -> thrown (mirrors a daemon hiccup -> backoff + retry).
// When the script is exhausted, fetch() returns "" (mirrors "no new logs").
class FakeStreamer : public LogStreamer {
public:
    struct Batch {
        std::string body;
        std::string throwMsg;   // non-empty => throw instead of returning body
    };

    void scheduleBody(std::string body)
    {
        std::lock_guard lock{mu_};
        script_.push(Batch{std::move(body), {}});
    }

    void scheduleThrow(std::string msg)
    {
        std::lock_guard lock{mu_};
        script_.push(Batch{{}, std::move(msg)});
    }

    std::size_t callCount() const { return callCount_.load(std::memory_order_acquire); }

    // Last `since` argument fetch() saw (for cursor-advance assertions).
    std::optional<std::chrono::system_clock::time_point> lastSince() const
    {
        std::lock_guard lock{mu_};
        return lastSince_;
    }

    drogon::Task<std::string> fetch(
        std::string                                          /*containerId*/,
        std::optional<std::chrono::system_clock::time_point> since) override
    {
        callCount_.fetch_add(1, std::memory_order_acq_rel);
        Batch b;
        bool empty = false;
        {
            std::lock_guard lock{mu_};
            lastSince_ = since;
            if (script_.empty()) {
                empty = true;
            } else {
                b = std::move(script_.front());
                script_.pop();
            }
        }
        if (empty) co_return std::string{};
        if (!b.throwMsg.empty()) throw std::runtime_error(b.throwMsg);
        co_return b.body;
    }

private:
    mutable std::mutex                                    mu_;
    std::queue<Batch>                                     script_;
    std::atomic<std::size_t>                              callCount_{0};
    std::optional<std::chrono::system_clock::time_point>  lastSince_;
};

trantor::EventLoopThread& loopThread()
{
    static trantor::EventLoopThread t{"ws-test-loop"};
    static const int kStart = [&]() { t.run(); return 0; }();
    (void)kStart;
    return t;
}

trantor::EventLoop* testLoop() { return loopThread().getLoop(); }

LogTailer::BackoffConfig fastBackoff()
{
    LogTailer::BackoffConfig b;
    b.initial      = 5ms;
    b.max          = 30ms;
    b.factor       = 1.5;
    b.pollInterval = 10ms;   // poll briskly so tests don't wait on 2s prod cadence
    b.loop         = testLoop();
    return b;
}

void startTailOnLoop(LogTailer& tailer, std::string id, std::string container)
{
    testLoop()->queueInLoop([&tailer, id, container]() {
        drogon::async_run([&tailer, id, container]() -> drogon::Task<void> {
            co_await tailer.start(id, container);
            co_return;
        });
    });
}

}  // namespace

// =========================================================================
// One poll batch -> parsed events on the bus.
// =========================================================================

TEST(LogTailerTest, EmitsParsedEventsToBus)
{
    FakeStreamer streamer;
    BusRegistry  registry;
    LogTailer    tailer{streamer, registry, fastBackoff()};

    streamer.scheduleBody(
        "Server starting with version 42\n"
        "1 client(s) online\n"
        "Track spa was set and updated\n");

    startTailOnLoop(tailer, "inst-A", "container-xyz");

    auto bus = registry.getOrCreate("inst-A");
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 3u; }));

    const auto timed_ = bus->recent(10);
    std::vector<acc::log::LogEvent> events;
    for (const auto& te_ : timed_) events.push_back(te_.event);
    ASSERT_GE(events.size(), 3u);
    EXPECT_TRUE(std::holds_alternative<acc::log::ServerStartingEvent>(events[0]));
    EXPECT_TRUE(std::holds_alternative<acc::log::NrClientsOnlineEvent>(events[1]));
    EXPECT_TRUE(std::holds_alternative<acc::log::TrackEvent>(events[2]));
    EXPECT_EQ(std::get<acc::log::ServerStartingEvent>(events[0]).version, 42);
    EXPECT_EQ(std::get<acc::log::NrClientsOnlineEvent>(events[1]).clients, 1);
    EXPECT_EQ(std::get<acc::log::TrackEvent>(events[2]).track, "spa");

    tailer.stop("inst-A");
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-A"); }));
}

// =========================================================================
// Events accumulate across multiple polls (successive non-empty batches).
// =========================================================================

TEST(LogTailerTest, EmitsAcrossMultiplePolls)
{
    FakeStreamer streamer;
    BusRegistry  registry;
    LogTailer    tailer{streamer, registry, fastBackoff()};

    streamer.scheduleBody("Server starting with version 9\n");
    streamer.scheduleBody("1 client(s) online\nTrack monza was set and updated\n");

    startTailOnLoop(tailer, "inst-S", "container");

    auto bus = registry.getOrCreate("inst-S");
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 3u; }));

    const auto timed_ = bus->recent(5);
    std::vector<acc::log::LogEvent> events;
    for (const auto& te_ : timed_) events.push_back(te_.event);
    ASSERT_GE(events.size(), 3u);
    EXPECT_EQ(std::get<acc::log::ServerStartingEvent>(events[0]).version, 9);
    EXPECT_EQ(std::get<acc::log::NrClientsOnlineEvent>(events[1]).clients, 1);
    EXPECT_EQ(std::get<acc::log::TrackEvent>(events[2]).track, "monza");

    tailer.stop("inst-S");
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-S"); }));
}

// =========================================================================
// fetch() throws => tailer backs off and retries (calls fetch() again).
// =========================================================================

TEST(LogTailerTest, RetriesAfterFetchThrows)
{
    FakeStreamer streamer;
    BusRegistry  registry;
    LogTailer    tailer{streamer, registry, fastBackoff()};

    streamer.scheduleThrow("daemon hiccup");
    streamer.scheduleBody("Server starting with version 1\n1 client(s) online\n");

    startTailOnLoop(tailer, "inst-R", "container");

    ASSERT_TRUE(waitFor([&]() { return streamer.callCount() >= 2u; }));
    auto bus = registry.getOrCreate("inst-R");
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 2u; }));

    const auto timed_ = bus->recent(5);
    std::vector<acc::log::LogEvent> events;
    for (const auto& te_ : timed_) events.push_back(te_.event);
    ASSERT_GE(events.size(), 2u);
    EXPECT_TRUE(std::holds_alternative<acc::log::ServerStartingEvent>(events[0]));
    EXPECT_TRUE(std::holds_alternative<acc::log::NrClientsOnlineEvent>(events[1]));

    tailer.stop("inst-R");
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-R"); }));
}

// =========================================================================
// Whole-second `since` overlap is de-duped by the nanosecond ts prefix.
// =========================================================================

TEST(LogTailerTest, DedupesOverlappingTimestampedLines)
{
    FakeStreamer streamer;
    BusRegistry  registry;
    LogTailer    tailer{streamer, registry, fastBackoff()};

    // Poll 1: two lines at :01 and :02.
    streamer.scheduleBody(
        "2026-05-22T10:00:01.000000000Z Server starting with version 1\n"
        "2026-05-22T10:00:02.000000000Z 1 client(s) online\n");
    // Poll 2: re-returns the :02 line (the second-boundary overlap) plus a new
    // :03 line. The :02 line must NOT be published again.
    streamer.scheduleBody(
        "2026-05-22T10:00:02.000000000Z 1 client(s) online\n"
        "2026-05-22T10:00:03.000000000Z Track spa was set and updated\n");

    startTailOnLoop(tailer, "inst-D", "container");

    auto bus = registry.getOrCreate("inst-D");
    // Three distinct events; wait for the third, then confirm no 4th appears.
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 3u; }));
    std::this_thread::sleep_for(60ms);   // allow extra polls to (not) double-emit
    EXPECT_EQ(bus->bufferedCount(), 3u)
        << "the overlapping :02 line must not be published twice";

    const auto timed_ = bus->recent(10);
    std::vector<acc::log::LogEvent> events;
    for (const auto& te_ : timed_) events.push_back(te_.event);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_TRUE(std::holds_alternative<acc::log::ServerStartingEvent>(events[0]));
    EXPECT_TRUE(std::holds_alternative<acc::log::NrClientsOnlineEvent>(events[1]));
    EXPECT_TRUE(std::holds_alternative<acc::log::TrackEvent>(events[2]));

    // After consuming a timestamped line the next poll's `since` advances off
    // the nullopt (backlog) cursor to a concrete instant.
    EXPECT_TRUE(streamer.lastSince().has_value());

    tailer.stop("inst-D");
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-D"); }));
}

// =========================================================================
// Double-start for the same id is a no-op.
// =========================================================================

TEST(LogTailerTest, DoubleStartIsNoOp)
{
    FakeStreamer streamer;
    BusRegistry  registry;
    LogTailer    tailer{streamer, registry, fastBackoff()};

    streamer.scheduleBody("Server starting with version 1\n");

    startTailOnLoop(tailer, "inst-D2", "c1");
    ASSERT_TRUE(waitFor([&]() { return tailer.isActive("inst-D2"); }));
    EXPECT_EQ(tailer.activeCount(), 1u);

    startTailOnLoop(tailer, "inst-D2", "c2");
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(tailer.activeCount(), 1u);

    tailer.stop("inst-D2");
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-D2"); }));
}

// =========================================================================
// stop() drops the bus from the registry.
// =========================================================================

TEST(LogTailerTest, StopRemovesBusFromRegistry)
{
    FakeStreamer streamer;
    BusRegistry  registry;
    LogTailer    tailer{streamer, registry, fastBackoff()};

    streamer.scheduleBody("Server starting with version 1\n");
    startTailOnLoop(tailer, "inst-X", "container");

    auto bus = registry.getOrCreate("inst-X");
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 1u; }));

    EXPECT_TRUE(registry.contains("inst-X"));
    tailer.stop("inst-X");
    EXPECT_FALSE(registry.contains("inst-X"));
    EXPECT_EQ(bus->bufferedCount(), 0u);
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-X"); }));
}
