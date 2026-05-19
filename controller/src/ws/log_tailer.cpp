// SPDX-License-Identifier: MIT
//
// Implementation of acc::ws::LogTailer. See header for design notes.

#include "ws/log_tailer.hpp"

#include "docker/client.hpp"
#include "docker/types.hpp"
#include "log/events.hpp"

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/coroutine.h>
#include <trantor/net/EventLoop.h>
#include <trantor/utils/Logger.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace acc::ws {

// -----------------------------------------------------------------------------
// DockerLogStreamer adapter (production)
// -----------------------------------------------------------------------------

DockerLogStreamer::DockerLogStreamer(acc::docker::Client& client)
    : client_(client)
{
}

drogon::Task<void> DockerLogStreamer::stream(std::string  containerId,
                                             bool         follow,
                                             ChunkCallback onChunk)
{
    acc::docker::LogOptions opts;
    opts.follow       = follow;
    opts.stdoutStream = true;
    opts.stderrStream = true;
    opts.timestamps   = false;

    co_await client_.streamLogs(containerId, opts, std::move(onChunk));
    co_return;
}

// -----------------------------------------------------------------------------
// LogTailer
// -----------------------------------------------------------------------------

LogTailer::LogTailer(LogStreamer& streamer, BusRegistry& busRegistry)
    : LogTailer(streamer, busRegistry, BackoffConfig{})
{
}

LogTailer::LogTailer(LogStreamer&  streamer,
                     BusRegistry&  busRegistry,
                     BackoffConfig backoff)
    : streamer_(streamer),
      busRegistry_(busRegistry),
      backoff_(backoff),
      parser_{}
{
}

LogTailer::~LogTailer()
{
    // Signal every tail to stop, drop the map entries, then wait until
    // every running coroutine observes the cancel and unwinds — the
    // coroutine bodies access `this` for `tails_` cleanup, so destroying
    // the LogTailer while a coroutine is suspended is UB. Spin-wait is
    // fine because cancel propagation is bounded by the backoff sleep
    // (typically ms in tests, capped at 60s in prod where the dtor
    // typically only runs at process shutdown).
    {
        std::lock_guard lock{mu_};
        for (auto& [_, t] : tails_) {
            t->cancel.store(true, std::memory_order_release);
        }
    }
    waitUntilQuiet();
    std::lock_guard lock{mu_};
    tails_.clear();
}

void LogTailer::waitUntilQuiet() const
{
    while (running_.load(std::memory_order_acquire) > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
}

std::shared_ptr<LogTailer::Tail> LogTailer::ensureTail(
    const std::string& instanceId,
    const std::string& containerId)
{
    auto it = tails_.find(instanceId);
    if (it != tails_.end()) {
        return nullptr;  // already running
    }
    auto t = std::make_shared<Tail>();
    t->containerId = containerId;
    tails_.emplace(instanceId, t);
    return t;
}

namespace {

// Split `chunk` into lines on '\n'. Trailing partial line is returned via
// `*carry` so the next chunk can prepend it. We deliberately keep this
// helper local — it's a few lines and intimately tied to the call site.
void splitLines(std::string_view chunk,
                std::string&     carry,
                std::vector<std::string>& out)
{
    if (chunk.empty()) return;

    std::string buf;
    buf.reserve(carry.size() + chunk.size());
    buf.append(carry);
    buf.append(chunk.data(), chunk.size());
    carry.clear();

    std::size_t start = 0;
    for (std::size_t i = 0; i < buf.size(); ++i) {
        if (buf[i] == '\n') {
            // Drop trailing CR if present.
            std::size_t end = i;
            if (end > start && buf[end - 1] == '\r') --end;
            out.emplace_back(buf.substr(start, end - start));
            start = i + 1;
        }
    }
    if (start < buf.size()) {
        carry.assign(buf.data() + start, buf.size() - start);
    }
}

// Compute the next backoff delay in the (initial, max, factor) schedule.
// `attempts` is the 1-based attempt counter (1 -> initial, 2 -> initial*factor,
// ...). Capped at `max`.
std::chrono::milliseconds nextBackoff(const LogTailer::BackoffConfig& cfg,
                                      int attempts)
{
    if (attempts < 1) attempts = 1;
    double ms = static_cast<double>(cfg.initial.count());
    for (int i = 1; i < attempts; ++i) {
        ms *= cfg.factor;
        if (ms >= static_cast<double>(cfg.max.count())) {
            return cfg.max;
        }
    }
    if (ms > static_cast<double>(cfg.max.count())) {
        ms = static_cast<double>(cfg.max.count());
    }
    return std::chrono::milliseconds{static_cast<long long>(ms)};
}

}  // namespace

drogon::Task<void> LogTailer::start(std::string instanceId,
                                    std::string containerId)
{
    // Register the tail under the lock. If one already exists for this
    // id we treat start() as a no-op (matching the "idempotent" contract).
    std::shared_ptr<Tail> tail;
    {
        std::lock_guard lock{mu_};
        tail = ensureTail(instanceId, containerId);
    }
    if (!tail) {
        co_return;
    }

    // Bump the "running coroutines" counter so the destructor knows to
    // wait for us. Decrement via RAII guard so we always unhook even on
    // exception. (Note: we deliberately *don't* put this before the
    // ensureTail check above — a no-op start() returns without ever
    // touching `this` after the early return, so it's safe to skip.)
    running_.fetch_add(1, std::memory_order_acq_rel);
    struct RunningGuard {
        std::atomic<int>* counter;
        ~RunningGuard() { counter->fetch_sub(1, std::memory_order_acq_rel); }
    } runningGuard{&running_};

    // Eagerly create the bus so any subscriber that joins before the
    // first event has somewhere to register itself.
    auto bus = busRegistry_.getOrCreate(instanceId);

    LOG_INFO << "log_tailer: starting for instance " << instanceId
             << " container " << containerId;

    int                   attempts = 0;
    std::string           carry;   // partial line spilled between chunks

    while (!tail->cancel.load(std::memory_order_acquire)) {
        try {
            auto& parser = parser_;
            auto  weakBus = std::weak_ptr<InstanceEventBus>{bus};
            auto  cancelFlag = std::weak_ptr<Tail>{tail};

            // streamer_.stream() is a coroutine; it returns when the
            // daemon closes the stream OR throws on transport error.
            // We hand it a callback that splits frames into lines and
            // publishes parsed events to the bus.
            co_await streamer_.stream(
                containerId,
                /*follow=*/true,
                [&parser, &carry, weakBus, cancelFlag](
                    int /*streamId*/, std::string_view chunk) {
                    // Stop accepting chunks if the tail was cancelled
                    // between feeds. (The Docker client may still deliver
                    // a buffered chunk after our cancel.)
                    if (auto t = cancelFlag.lock(); !t || t->cancel.load(
                            std::memory_order_acquire)) {
                        return;
                    }
                    auto bb = weakBus.lock();
                    if (!bb) return;

                    std::vector<std::string> lines;
                    splitLines(chunk, carry, lines);
                    for (const auto& line : lines) {
                        if (auto ev = parser.parseLine(line)) {
                            bb->publish(std::move(*ev));
                        }
                    }
                });

            // Clean stream end (docker closed without throwing). Reset
            // the backoff so the next reconnect starts at `initial`.
            attempts = 0;

            if (tail->cancel.load(std::memory_order_acquire)) break;
        } catch (const std::exception& ex) {
            LOG_WARN << "log_tailer: stream for instance " << instanceId
                     << " failed: " << ex.what();
        } catch (...) {
            LOG_WARN << "log_tailer: stream for instance " << instanceId
                     << " failed: unknown exception";
        }

        if (tail->cancel.load(std::memory_order_acquire)) break;

        ++attempts;
        const auto delay = nextBackoff(backoff_, attempts);
        LOG_INFO << "log_tailer: backoff " << delay.count() << "ms for instance "
                 << instanceId << " (attempt " << attempts << ")";

        // Sleep cooperatively via Drogon's timer awaiter. The delay is
        // a double-seconds value to match drogon::sleepCoro's API. The
        // loop pointer defaults to the framework's main loop; tests
        // inject their own (an EventLoopThread).
        auto* loop = backoff_.loop != nullptr
                         ? backoff_.loop
                         : drogon::app().getLoop();
        if (loop != nullptr) {
            const double seconds =
                static_cast<double>(delay.count()) / 1000.0;
            co_await drogon::sleepCoro(loop, seconds);
        }
    }

    LOG_INFO << "log_tailer: stopping for instance " << instanceId;

    // Drop the tail from the map. We do NOT remove the bus here — that's
    // the caller's job via stop(), since tests may want to inspect the
    // bus after a clean stream end.
    {
        std::lock_guard lock{mu_};
        if (auto it = tails_.find(instanceId);
            it != tails_.end() && it->second.get() == tail.get()) {
            tails_.erase(it);
        }
    }
    co_return;
}

void LogTailer::stop(std::string_view instanceId)
{
    std::shared_ptr<Tail> tail;
    {
        std::lock_guard lock{mu_};
        if (auto it = tails_.find(std::string{instanceId}); it != tails_.end()) {
            tail = it->second;
            tails_.erase(it);
        }
    }
    if (tail) {
        tail->cancel.store(true, std::memory_order_release);
    }
    busRegistry_.remove(instanceId);
}

bool LogTailer::isActive(std::string_view instanceId) const
{
    std::lock_guard lock{mu_};
    return tails_.find(std::string{instanceId}) != tails_.end();
}

std::size_t LogTailer::activeCount() const
{
    std::lock_guard lock{mu_};
    return tails_.size();
}

}  // namespace acc::ws
