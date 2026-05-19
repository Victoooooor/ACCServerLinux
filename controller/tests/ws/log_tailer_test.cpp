// SPDX-License-Identifier: MIT
//
// Tests for LogTailer.
//
// Strategy: implement the LogStreamer interface with a scripted source
// (no real Docker client needed). The fake emits a queue of chunks (one
// per call to stream()), each chunk fed verbatim into the tailer's
// parsing pipeline. We drive the tailer on a real trantor EventLoop in
// a background thread (no Drogon HTTP framework — just the event loop)
// so the coroutine + sleepCoro work without spinning up the controller.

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
#include <condition_variable>
#include <cstddef>
#include <mutex>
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

// Wait for `pred()` to return true, polling every 5ms. Fails the test
// (via ASSERT_*) if the deadline expires. Used so test assertions don't
// race the background coroutine.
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

// A scripted LogStreamer: each call to stream() pops the next "run" off
// the script. A run is either:
//   * a string of chunks to emit, then a clean return (mirrors docker
//     closing the connection without error);
//   * a thrown exception (mirrors docker daemon hiccup -> reconnect).
//
// The fake counts how many times stream() has been called so the test
// can assert on reconnect behaviour.
class FakeStreamer : public LogStreamer {
public:
    struct Run {
        std::vector<std::string> chunks;   // each emitted on a separate callback
        std::string              throwMsg; // non-empty => throw after emitting
        bool                     blockForever{false};   // for cancellation tests
    };

    // Append a "clean" run to the script.
    void scheduleClean(std::vector<std::string> chunks)
    {
        std::lock_guard lock{mu_};
        Run r;
        r.chunks = std::move(chunks);
        script_.push(std::move(r));
    }

    // Append a "throwing" run to the script.
    void scheduleThrow(std::string msg, std::vector<std::string> emitFirst = {})
    {
        std::lock_guard lock{mu_};
        Run r;
        r.chunks   = std::move(emitFirst);
        r.throwMsg = std::move(msg);
        script_.push(std::move(r));
    }

    // Append a "block forever" run — emits chunks then sits until the
    // tailer cancels (callback's weak ptr unlocks).
    void scheduleBlock(std::vector<std::string> chunks)
    {
        std::lock_guard lock{mu_};
        Run r;
        r.chunks       = std::move(chunks);
        r.blockForever = true;
        script_.push(std::move(r));
    }

    std::size_t callCount() const
    {
        return callCount_.load(std::memory_order_acquire);
    }

    // Signal the streamer to stop blocking. Set this from the test once
    // the assertions are done so the coroutine can unwind cleanly before
    // the test body destroys the FakeStreamer.
    void releaseBlock() { releaseBlock_.store(true, std::memory_order_release); }

    // The loop pointer is required so the blocking-mode waits use
    // drogon::sleepCoro (cooperative) instead of std::this_thread::sleep_for
    // (which would block the trantor event loop and serialise every test).
    void setLoop(trantor::EventLoop* l) { loop_ = l; }

    // Number of stream() invocations currently suspended inside the fake.
    // The test waits for this to reach 0 after releaseBlock() so the
    // coroutine has fully unwound before the FakeStreamer is destroyed.
    int activeStreams() const
    {
        return active_.load(std::memory_order_acquire);
    }

    drogon::Task<void> stream(std::string  /*containerId*/,
                              bool         /*follow*/,
                              ChunkCallback onChunk) override
    {
        active_.fetch_add(1, std::memory_order_acq_rel);
        callCount_.fetch_add(1, std::memory_order_acq_rel);

        // RAII helper so we always decrement on exit (even via throw).
        struct ActiveGuard {
            std::atomic<int>* a;
            ~ActiveGuard() { a->fetch_sub(1, std::memory_order_acq_rel); }
        } guard{&active_};

        Run r;
        bool scriptEmpty = false;
        {
            std::lock_guard lock{mu_};
            if (script_.empty()) {
                scriptEmpty = true;
            } else {
                r = std::move(script_.front());
                script_.pop();
            }
        }
        if (scriptEmpty) {
            // Mirror real Docker follow-mode: park until released. Use
            // cooperative sleep so the trantor loop keeps processing
            // other work (parallel tests, the tailer's own poll points).
            while (!releaseBlock_.load(std::memory_order_acquire)) {
                if (loop_) co_await drogon::sleepCoro(loop_, 0.005);
                else std::this_thread::sleep_for(5ms);
            }
            co_return;
        }

        for (const auto& c : r.chunks) {
            onChunk(/*stream=*/1, c);
        }
        if (r.blockForever) {
            while (!releaseBlock_.load(std::memory_order_acquire)) {
                if (loop_) co_await drogon::sleepCoro(loop_, 0.005);
                else std::this_thread::sleep_for(5ms);
            }
        }
        if (!r.throwMsg.empty()) {
            throw std::runtime_error(r.throwMsg);
        }
        co_return;
    }

private:
    mutable std::mutex       mu_;
    std::queue<Run>          script_;
    std::atomic<std::size_t> callCount_{0};
    std::atomic<int>         active_{0};
    std::atomic<bool>        releaseBlock_{false};
    trantor::EventLoop*      loop_{nullptr};
};

}  // namespace

// =========================================================================
// Single-event-loop harness — one EventLoopThread shared across tests.
// =========================================================================

namespace {

trantor::EventLoopThread& loopThread()
{
    static trantor::EventLoopThread t{"ws-test-loop"};
    static const int kStart = [&]() {
        t.run();
        return 0;
    }();
    (void)kStart;
    return t;
}

trantor::EventLoop* testLoop()
{
    return loopThread().getLoop();
}

}  // namespace

// =========================================================================
// Basic streaming: a scripted log stream produces parsed events on the bus.
// =========================================================================

TEST(LogTailerTest, EmitsParsedEventsToBus)
{
    FakeStreamer   streamer;
    streamer.setLoop(testLoop());
    BusRegistry    registry;
    LogTailer::BackoffConfig backoff;
    backoff.initial = 10ms;
    backoff.max     = 50ms;
    backoff.loop    = testLoop();

    LogTailer tailer{streamer, registry, backoff};

    // The parser recognises lines like "Server starting with version 42",
    // "1 client(s) online", "Track spa was set and updated", etc.
    streamer.scheduleClean({
        "Server starting with version 42\n"
        "1 client(s) online\n"
        "Track spa was set and updated\n"
    });

    testLoop()->queueInLoop([&]() {
        drogon::async_run([&]() -> drogon::Task<void> {
            co_await tailer.start("inst-A", "container-xyz");
            co_return;
        });
    });

    auto bus = registry.getOrCreate("inst-A");

    // Wait for parser to publish three events.
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 3u; }));

    const auto events = bus->recent(10);
    ASSERT_GE(events.size(), 3u);
    EXPECT_TRUE(std::holds_alternative<acc::log::ServerStartingEvent>(events[0]));
    EXPECT_TRUE(std::holds_alternative<acc::log::NrClientsOnlineEvent>(events[1]));
    EXPECT_TRUE(std::holds_alternative<acc::log::TrackEvent>(events[2]));

    EXPECT_EQ(std::get<acc::log::ServerStartingEvent>(events[0]).version, 42);
    EXPECT_EQ(std::get<acc::log::NrClientsOnlineEvent>(events[1]).clients, 1);
    EXPECT_EQ(std::get<acc::log::TrackEvent>(events[2]).track, "spa");

    tailer.stop("inst-A");
    streamer.releaseBlock();
    // Wait for the coroutine to fully unwind so destruction of `streamer`
    // and `tailer` doesn't race with the suspended frame.
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-A"); }));
    EXPECT_TRUE(waitFor([&]() { return streamer.activeStreams() == 0; }));
}

// =========================================================================
// Lines split across two chunks reassemble correctly.
// =========================================================================

TEST(LogTailerTest, ChunksSplitMidLineReassemble)
{
    FakeStreamer   streamer;
    streamer.setLoop(testLoop());
    BusRegistry    registry;
    LogTailer::BackoffConfig backoff;
    backoff.initial = 10ms;
    backoff.loop    = testLoop();

    LogTailer tailer{streamer, registry, backoff};

    // Two chunks: the first ends mid-line, second completes it.
    streamer.scheduleClean({
        "Server starting with version 9\n1 cli",
        "ent(s) online\nTrack monza was set and updated\n",
    });

    testLoop()->queueInLoop([&]() {
        drogon::async_run([&]() -> drogon::Task<void> {
            co_await tailer.start("inst-S", "container");
            co_return;
        });
    });

    auto bus = registry.getOrCreate("inst-S");
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 3u; }));

    const auto events = bus->recent(5);
    ASSERT_GE(events.size(), 3u);
    EXPECT_EQ(std::get<acc::log::ServerStartingEvent>(events[0]).version, 9);
    EXPECT_EQ(std::get<acc::log::NrClientsOnlineEvent>(events[1]).clients, 1);
    EXPECT_EQ(std::get<acc::log::TrackEvent>(events[2]).track, "monza");

    tailer.stop("inst-S");
    streamer.releaseBlock();
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-S"); }));
    EXPECT_TRUE(waitFor([&]() { return streamer.activeStreams() == 0; }));
}

// =========================================================================
// Streamer throws => tailer reconnects (calls stream() again).
// =========================================================================

TEST(LogTailerTest, ReconnectsAfterStreamThrows)
{
    FakeStreamer   streamer;
    streamer.setLoop(testLoop());
    BusRegistry    registry;
    LogTailer::BackoffConfig backoff;
    backoff.initial = 5ms;
    backoff.max     = 20ms;
    backoff.factor  = 1.5;
    backoff.loop    = testLoop();

    LogTailer tailer{streamer, registry, backoff};

    streamer.scheduleThrow("daemon hiccup",
                           {"Server starting with version 1\n"});
    streamer.scheduleClean({"1 client(s) online\n"});

    testLoop()->queueInLoop([&]() {
        drogon::async_run([&]() -> drogon::Task<void> {
            co_await tailer.start("inst-R", "container");
            co_return;
        });
    });

    // Wait for both runs to consume (callCount == 2 means reconnect happened).
    ASSERT_TRUE(waitFor([&]() { return streamer.callCount() >= 2u; }));
    auto bus = registry.getOrCreate("inst-R");
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 2u; }));

    const auto events = bus->recent(5);
    ASSERT_GE(events.size(), 2u);
    EXPECT_TRUE(std::holds_alternative<acc::log::ServerStartingEvent>(events[0]));
    EXPECT_TRUE(std::holds_alternative<acc::log::NrClientsOnlineEvent>(events[1]));

    tailer.stop("inst-R");
    streamer.releaseBlock();
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-R"); }));
    EXPECT_TRUE(waitFor([&]() { return streamer.activeStreams() == 0; }));
}

// =========================================================================
// Double-start for the same id is a no-op.
// =========================================================================

TEST(LogTailerTest, DoubleStartIsNoOp)
{
    FakeStreamer   streamer;
    streamer.setLoop(testLoop());
    BusRegistry    registry;
    LogTailer::BackoffConfig backoff;
    backoff.initial = 10ms;
    backoff.loop    = testLoop();

    LogTailer tailer{streamer, registry, backoff};

    streamer.scheduleClean({"Server starting with version 1\n"});

    testLoop()->queueInLoop([&]() {
        drogon::async_run([&]() -> drogon::Task<void> {
            co_await tailer.start("inst-D", "c1");
            co_return;
        });
    });

    ASSERT_TRUE(waitFor([&]() { return tailer.isActive("inst-D"); }));
    EXPECT_EQ(tailer.activeCount(), 1u);

    // Second start should not register a second tail.
    testLoop()->queueInLoop([&]() {
        drogon::async_run([&]() -> drogon::Task<void> {
            co_await tailer.start("inst-D", "c2");
            co_return;
        });
    });
    // Give the no-op coroutine time to dispatch and complete.
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(tailer.activeCount(), 1u);

    tailer.stop("inst-D");
    streamer.releaseBlock();
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-D"); }));
    EXPECT_TRUE(waitFor([&]() { return streamer.activeStreams() == 0; }));
}

// =========================================================================
// stop() drops the bus from the registry.
// =========================================================================

TEST(LogTailerTest, StopRemovesBusFromRegistry)
{
    FakeStreamer   streamer;
    streamer.setLoop(testLoop());
    BusRegistry    registry;
    LogTailer::BackoffConfig backoff;
    backoff.initial = 10ms;
    backoff.loop    = testLoop();

    LogTailer tailer{streamer, registry, backoff};
    streamer.scheduleClean({"Server starting with version 1\n"});

    testLoop()->queueInLoop([&]() {
        drogon::async_run([&]() -> drogon::Task<void> {
            co_await tailer.start("inst-X", "container");
            co_return;
        });
    });

    auto bus = registry.getOrCreate("inst-X");
    ASSERT_TRUE(waitFor([&]() { return bus->bufferedCount() >= 1u; }));

    EXPECT_TRUE(registry.contains("inst-X"));
    tailer.stop("inst-X");
    EXPECT_FALSE(registry.contains("inst-X"));
    // The shared_ptr we hold is still valid; the bus we held is cleared.
    EXPECT_EQ(bus->bufferedCount(), 0u);
    streamer.releaseBlock();
    EXPECT_TRUE(waitFor([&]() { return !tailer.isActive("inst-X"); }));
    EXPECT_TRUE(waitFor([&]() { return streamer.activeStreams() == 0; }));
}
