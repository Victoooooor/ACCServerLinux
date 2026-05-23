// SPDX-License-Identifier: Apache-2.0
//
// Per-instance Docker log tailer with reconnect + line parsing.
//
// LogTailer owns one long-running coroutine per active ACC instance. The
// coroutine calls Docker's `GET /containers/{id}/logs?follow=1` via the
// supplied streamer, splits each chunk into lines, runs them through
// `acc::log::Parser`, and publishes the typed events onto the per-instance
// bus the registry exposes.
//
// Reconnect: if the streamer throws (daemon hiccup, container restart, etc.)
// we wait an exponentially-growing delay (1s, 2s, 4s, ..., capped at 60s)
// and reconnect — forever, until `stop()` is called. The delay resets on a
// clean stream-end (docker closed the connection without an error).
//
// Cancellation: the running coroutine watches an atomic stop flag. Today
// drogon::HttpClient's response is delivered all-at-once (see KNOWN
// LIMITATION in docker/client.cpp), so cancellation takes effect at the
// next chunk boundary or at the start of the next backoff sleep —
// whichever comes first.
//
// Testability: the `LogStreamer` interface below abstracts the only Docker
// verb this module needs. Production wires it via the `DockerLogStreamer`
// adapter (wraps acc::docker::Client::streamLogs); tests implement the
// interface directly with a scripted chunk source so we cover end-to-end
// behaviour without a live daemon.

#pragma once

#include "log/parser.hpp"
#include "ws/bus_registry.hpp"

#include <drogon/utils/coroutine.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace trantor {
class EventLoop;
}

// Forward declarations
namespace acc::docker {
class  Client;
struct LogOptions;
}

namespace acc::ws {

// Abstract single-verb interface so LogTailer can be tested without
// constructing an acc::docker::Client.
//
// fetch() retrieves one batch of container log output and returns it as a
// single string. This is a POLLING interface, not a streaming one: drogon
// 1.9.x's HttpClient buffers the whole response body before the coroutine
// resumes, so docker-logs `follow=1` never yields incrementally on a live
// container (the await would block until the container stops). The tailer
// therefore polls fetch() on an interval instead.
//
//   since: nullopt  => return a recent backlog (docker `tail=N`), used for
//                      the very first poll so a freshly-opened log view has
//                      history.
//          time_pt  => docker `since=<unix-seconds>`. Whole-second
//                      granularity (Docker API limit), so consecutive polls
//                      re-fetch the boundary second; the tailer de-dupes by
//                      the nanosecond `timestamps=1` prefix on each line.
//
// Returns the de-framed, RFC3339Nano-timestamp-prefixed log text. Throws on
// transport / HTTP error; the tailer reacts by backing off and retrying.
class LogStreamer {
public:
    virtual drogon::Task<std::string> fetch(
        std::string                                          containerId,
        std::optional<std::chrono::system_clock::time_point> since) = 0;

    virtual ~LogStreamer() = default;
};

// Production adapter — wraps acc::docker::Client::streamLogs (non-follow).
// Defined out of line in log_tailer.cpp so we don't pull the full
// <docker/client.hpp> into every TU that #includes this header.
class DockerLogStreamer : public LogStreamer {
public:
    explicit DockerLogStreamer(acc::docker::Client& client);

    drogon::Task<std::string> fetch(
        std::string                                          containerId,
        std::optional<std::chrono::system_clock::time_point> since) override;

private:
    acc::docker::Client& client_;
};

class LogTailer {
public:
    // Backoff knobs. Exposed so tests can dial them down to milliseconds
    // rather than seconds. `loop` is the trantor EventLoop used for
    // co_await sleep between reconnects — defaults to drogon::app()'s
    // own loop. Tests inject their own (an EventLoopThread) so the
    // tailer can run without bringing up the full HTTP framework.
    struct BackoffConfig {
        std::chrono::milliseconds initial{std::chrono::seconds{1}};
        std::chrono::milliseconds max    {std::chrono::seconds{60}};
        double                    factor{2.0};
        trantor::EventLoop*       loop{nullptr};  // nullptr => drogon::app().getLoop()
        // Delay between successful log polls. The live console lags real time
        // by at most this interval. Tests dial it down to milliseconds.
        std::chrono::milliseconds pollInterval{std::chrono::seconds{2}};
    };

    // streamer / busRegistry must outlive this tailer. Parser is held by
    // value because Parser construction is cheap (per-line) but Impl
    // (regexes) is expensive — we want one Parser owned by the tailer
    // and shared across instances.
    //
    // Two overloads instead of a defaulted BackoffConfig parameter: the
    // BackoffConfig's nested default member initializers reference the
    // class still being defined at the point the default arg would be
    // parsed, which GCC rejects (the type isn't complete inside its own
    // declaration). Splitting into two ctors sidesteps that.
    LogTailer(LogStreamer& streamer, BusRegistry& busRegistry);
    LogTailer(LogStreamer&  streamer,
              BusRegistry&  busRegistry,
              BackoffConfig backoff);

    LogTailer(const LogTailer&)            = delete;
    LogTailer& operator=(const LogTailer&) = delete;
    LogTailer(LogTailer&&)                 = delete;
    LogTailer& operator=(LogTailer&&)      = delete;

    ~LogTailer();

    // Launch a tailer for `instanceId` -> `containerId`. Returns a Task
    // that callers can co_await (it completes when stop() is called for
    // this id, or when the streamer terminates cleanly + the caller did
    // not request follow-mode). Calling start() twice for the same id is
    // a no-op (the existing tailer keeps running).
    drogon::Task<void> start(std::string instanceId,
                             std::string containerId);

    // Request graceful cancellation of the tailer for `instanceId` and
    // drop the bus from the registry. Returns immediately; the running
    // coroutine will observe the flag at its next poll point.
    void stop(std::string_view instanceId);

    // True iff there is a running tailer for `instanceId`.
    [[nodiscard]] bool isActive(std::string_view instanceId) const;

    // Total count of currently-active tailers.
    [[nodiscard]] std::size_t activeCount() const;

    // Block until every active tailer coroutine has exited. Useful in
    // tests so the LogTailer can be destroyed without racing the
    // running coroutines. Production code typically lets the LogTailer
    // live for the entire app lifetime, so this isn't called there.
    void waitUntilQuiet() const;

private:
    struct Tail {
        std::atomic<bool>                cancel{false};
        std::string                      containerId;
    };

    // Find or create the Tail record for `instanceId`. Returns nullptr if
    // a tail already exists (caller should not double-start). Caller must
    // hold mu_.
    std::shared_ptr<Tail> ensureTail(const std::string& instanceId,
                                     const std::string& containerId);

    LogStreamer&                                          streamer_;
    BusRegistry&                                          busRegistry_;
    BackoffConfig                                         backoff_;
    log::Parser                                           parser_;

    mutable std::mutex                                    mu_;
    std::unordered_map<std::string, std::shared_ptr<Tail>> tails_;
    // Count of coroutines currently executing inside start(). Bumped on
    // entry, decremented on exit. The destructor signals every cancel
    // flag and then spin-waits on this counter so no running coroutine
    // is left holding a reference to *this after destruction.
    mutable std::atomic<int>                              running_{0};
};

}  // namespace acc::ws
