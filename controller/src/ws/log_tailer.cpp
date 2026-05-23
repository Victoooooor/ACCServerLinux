// SPDX-License-Identifier: Apache-2.0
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
#include <cstdio>
#include <ctime>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace acc::ws {

// -----------------------------------------------------------------------------
// DockerLogStreamer adapter (production)
// -----------------------------------------------------------------------------

DockerLogStreamer::DockerLogStreamer(acc::docker::Client& client)
    : client_(client)
{
}

drogon::Task<std::string> DockerLogStreamer::fetch(
    std::string                                          containerId,
    std::optional<std::chrono::system_clock::time_point> since)
{
    acc::docker::LogOptions opts;
    opts.follow       = false;   // critical: follow never completes -> hangs
    opts.stdoutStream = true;
    opts.stderrStream = true;
    opts.timestamps   = true;    // tailer needs per-line ts to advance + de-dupe
    if (since) {
        opts.since = since;
    } else {
        // First poll with no cursor: grab a bounded recent backlog so a
        // freshly-opened log view shows history rather than only future lines.
        opts.tail = std::string{"500"};
    }

    std::string body;
    co_await client_.streamLogs(
        containerId, opts,
        [&body](int /*stream*/, std::string_view chunk) {
            body.append(chunk.data(), chunk.size());
        });
    co_return body;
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

// Parse the RFC3339Nano timestamp Docker prepends when `timestamps=1`, e.g.
// "2026-05-22T18:48:38.123456789Z the actual log line". On success returns the
// parsed instant and a view of the line content after the first space. On any
// parse failure returns {nullopt, whole-line} so the caller still publishes the
// line (it just can't advance/de-dupe by ts). UTC: Docker always emits 'Z'.
std::pair<std::optional<std::chrono::system_clock::time_point>, std::string_view>
parseTsPrefix(std::string_view line)
{
    const auto sp = line.find(' ');
    if (sp == std::string_view::npos) return {std::nullopt, line};

    const std::string ts{line.substr(0, sp)};
    const std::string_view rest = line.substr(sp + 1);

    int y, mo, d, h, mi, s;
    if (std::sscanf(ts.c_str(), "%d-%d-%dT%d:%d:%d",
                    &y, &mo, &d, &h, &mi, &s) != 6) {
        return {std::nullopt, line};
    }

    long long nanos = 0;
    if (const auto dot = ts.find('.'); dot != std::string::npos) {
        std::string frac;
        for (std::size_t i = dot + 1; i < ts.size() && std::isdigit(
                 static_cast<unsigned char>(ts[i])); ++i) {
            frac.push_back(ts[i]);
        }
        frac.resize(9, '0');   // pad (".123" -> 123ms) or truncate to ns
        nanos = std::stoll(frac);
    }

    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon  = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min  = mi;
    tm.tm_sec  = s;
    const std::time_t secs = ::timegm(&tm);   // interpret as UTC (glibc)
    if (secs == static_cast<std::time_t>(-1)) return {std::nullopt, line};

    auto tp = std::chrono::system_clock::from_time_t(secs)
            + std::chrono::nanoseconds{nanos};
    return {tp, rest};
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

    int attempts = 0;   // consecutive fetch failures -> exponential backoff

    // Query cursor (whole-second, fed to docker `since`) and the precise
    // de-dupe cursor (nanosecond ts of the last line we actually published).
    // Both nullopt on the first poll: fetch() then returns a recent backlog.
    std::optional<std::chrono::system_clock::time_point> sinceCursor;
    std::optional<std::chrono::system_clock::time_point> lastEmitted;

    while (!tail->cancel.load(std::memory_order_acquire)) {
        bool ok = false;
        try {
            const std::string body =
                co_await streamer_.fetch(containerId, sinceCursor);

            if (tail->cancel.load(std::memory_order_acquire)) break;

            // Split into complete (newline-terminated) lines; a trailing
            // partial line is discarded — the next poll re-fetches its
            // second and parses it once whole. (Docker non-follow returns
            // whole lines, so this is the rare process-mid-write case.)
            std::string              discardCarry;
            std::vector<std::string> lines;
            splitLines(body, discardCarry, lines);

            for (const auto& raw : lines) {
                auto [ts, content] = parseTsPrefix(raw);

                // De-dupe the whole-second overlap: docker `since` is
                // second-granular, so each poll re-returns lines from the
                // boundary second. Skip anything at/before the last emit.
                if (ts && lastEmitted && *ts <= *lastEmitted) continue;

                if (ts) {
                    lastEmitted = *ts;
                    // Next `since` = the second containing this line, so we
                    // never skip a later line sharing that second.
                    sinceCursor = std::chrono::time_point_cast<
                        std::chrono::seconds>(*ts);
                }

                if (auto ev = parser_.parseLine(content)) {
                    // Carry the line's real Docker timestamp (epoch millis) so
                    // the UI shows the log's true time on live + backfill. 0
                    // when the line had no parseable ts (WS falls back to now).
                    const std::int64_t tsMs =
                        ts ? std::chrono::duration_cast<std::chrono::milliseconds>(
                                 ts->time_since_epoch())
                                 .count()
                           : 0;
                    bus->publish(std::move(*ev), tsMs);
                }
            }
            ok = true;
            attempts = 0;
        } catch (const std::exception& ex) {
            LOG_WARN << "log_tailer: fetch for instance " << instanceId
                     << " failed: " << ex.what();
        } catch (...) {
            LOG_WARN << "log_tailer: fetch for instance " << instanceId
                     << " failed: unknown exception";
        }

        if (tail->cancel.load(std::memory_order_acquire)) break;

        // Sleep before the next poll: the steady poll interval on success,
        // exponential backoff after a failure. Cooperative via Drogon's
        // timer awaiter (loop defaults to the framework loop; tests inject).
        std::chrono::milliseconds delay;
        if (ok) {
            delay = backoff_.pollInterval;
        } else {
            ++attempts;
            delay = nextBackoff(backoff_, attempts);
            LOG_INFO << "log_tailer: backoff " << delay.count()
                     << "ms for instance " << instanceId
                     << " (attempt " << attempts << ")";
        }

        auto* loop = backoff_.loop != nullptr
                         ? backoff_.loop
                         : drogon::app().getLoop();
        if (loop != nullptr) {
            co_await drogon::sleepCoro(
                loop, static_cast<double>(delay.count()) / 1000.0);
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
