// SPDX-License-Identifier: Apache-2.0
//
// Async Docker Engine API client.
//
// Talks to the docker-socket-proxy (Tecnativa) sitting in front of the real
// /var/run/docker.sock — see docs/architecture.md "Docker Engine API access
// pattern". The proxy restricts which verbs are visible to this controller
// so a controller compromise is not equivalent to host root.
//
// API style:
//   * Every method returns `drogon::Task<T>` so callers can `co_await`
//     them from any Drogon event-loop context.
//   * Inputs that don't outlive the call are `std::string_view`; returns
//     are owned values (string, struct).
//   * Errors surface as exceptions in the `acc::docker::DockerError`
//     hierarchy (see errors.hpp) — never as nullopt/error_code. This keeps
//     the happy path readable in coroutines.
//
// Threading:
//   * Construction (`Client(Config)`) is cheap and lazy — the underlying
//     `drogon::HttpClient` is materialized on first use so test instances
//     can be created without Drogon's app() being running.
//   * The Client is thread-safe to share across event loops: each call
//     constructs its own HttpRequestPtr and the underlying HttpClient is
//     itself shared_ptr-managed by Drogon.

#pragma once

#include "docker/errors.hpp"
#include "docker/types.hpp"

#include <drogon/HttpClient.h>
#include <drogon/utils/coroutine.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace acc::docker {

class Client {
public:
    struct Config {
        // e.g. "http://docker-socket-proxy:2375". MUST start with http://
        // or https:// — drogon::HttpClient parses the scheme to decide TLS.
        std::string baseUrl;

        // Docker Engine API version. The path prefix becomes "/<apiVersion>"
        // for every request. Default targets v1.43 (stable, supported by
        // Docker 24+, matches the controller's tested integration version).
        std::string apiVersion{"v1.43"};

        // Per-request timeout. Docker's log streaming endpoints can run
        // arbitrarily long when follow=true; streamLogs() explicitly opts
        // out of this timeout. All other methods enforce it.
        std::chrono::milliseconds timeout{std::chrono::seconds{30}};
    };

    explicit Client(Config cfg);

    // Test injection seam: lets a unit test hand us a pre-built HttpClient
    // (e.g. one pointed at a localhost mock). Production code uses the
    // single-arg ctor.
    Client(Config cfg, drogon::HttpClientPtr http);

    // Non-copyable, movable.
    Client(const Client&)            = delete;
    Client& operator=(const Client&) = delete;
    Client(Client&&) noexcept;
    Client& operator=(Client&&) noexcept;
    ~Client();

    // Hits GET /_ping. Returns the response body ("OK" on healthy daemons).
    // Useful as a controller-side smoke check at startup and in tests.
    drogon::Task<std::string> ping();

    // POST /containers/create + GET /containers/{id}/json. We inspect right
    // after creation so callers immediately get the full state block (incl.
    // assigned id and image-id) instead of just the create envelope.
    drogon::Task<ContainerInspectResult> createContainer(
        const ContainerCreateSpec& spec);

    // POST /containers/{id}/start. No body. 204 on success, 304 if already
    // started (we treat 304 as success, matching docker CLI behaviour).
    drogon::Task<void> startContainer(std::string_view id);

    // POST /containers/{id}/stop. Sends SIGTERM, waits `grace` seconds,
    // then SIGKILL. 204 on success, 304 if already stopped.
    drogon::Task<void> stopContainer(
        std::string_view id,
        std::chrono::seconds grace = std::chrono::seconds{10});

    // POST /containers/{id}/pause. 204 on success.
    drogon::Task<void> pauseContainer(std::string_view id);

    // POST /containers/{id}/unpause. 204 on success.
    drogon::Task<void> unpauseContainer(std::string_view id);

    // DELETE /containers/{id}?force={0|1}. force=true is required to
    // remove a running container (otherwise daemon returns 409). 204 on
    // success, 404 if already gone (caller usually treats as success).
    drogon::Task<void> removeContainer(std::string_view id, bool force = false);

    // GET /containers/{id}/json.
    drogon::Task<ContainerInspectResult> inspectContainer(std::string_view id);

    // GET /containers/json (+ filters). Defaults: all=false (only running).
    drogon::Task<std::vector<ContainerSummary>> listContainers(
        const ContainerListFilter& filter = {});

    // GET /containers/{id}/logs.
    //
    // Docker frames its log stream with an 8-byte header per chunk:
    //
    //   byte 0     : stream id (1=stdout, 2=stderr)
    //   bytes 1-3  : reserved (zeros)
    //   bytes 4-7  : payload length, big-endian uint32
    //
    // We parse the framing and invoke `onChunk(streamId, payload)` for
    // each complete frame. The callback runs on the network thread —
    // keep it cheap or post heavy work onto another loop.
    //
    // The coroutine completes when the daemon closes the connection
    // (follow=false case) or when streaming fails. follow=true streams
    // will run indefinitely; cancellation today is by destroying the
    // owning task — a more graceful cancel API is a follow-up.
    drogon::Task<void> streamLogs(
        std::string_view id,
        const LogOptions& opts,
        std::function<void(int stream, std::string_view chunk)> onChunk);

    // Test-visible API surface — the Docker log-stream framing parser is
    // also unit-tested directly via a free function in client.cpp so a
    // mock HTTP daemon isn't required to cover the wire-protocol edges.
    // See `parseLogFrames` in client.cpp.

private:
    Config                cfg_;
    drogon::HttpClientPtr http_;   // lazily initialized; never null after first use

    // Materialize http_ on demand. Splits construction from first use so
    // tests can build a Client without an event loop being available.
    drogon::HttpClientPtr ensureClient();
};

// ---------- Stream framing parser (exposed for tests) ----------
//
// A single Docker log frame. `stream` is the byte read from the header
// (1=stdout, 2=stderr; 0=stdin and 3+ are reserved by the spec but the
// parser accepts them and leaves interpretation to the caller).
struct LogFrame {
    int         stream{0};
    std::string payload;
};

// Streaming frame accumulator. Feed bytes via `feed()`; for each completed
// frame the supplied callback is invoked. Bytes spanning multiple feeds
// are buffered internally — i.e. the parser handles partial headers,
// partial payloads, and multiple frames-per-feed transparently.
//
// Why a class rather than a free function: the underlying socket reads
// can deliver any-sized chunks, so a stateful accumulator is the natural
// shape. The class is also trivially copyable-of-state for fuzz harnesses.
class LogStreamParser {
public:
    using FrameCallback = std::function<void(int stream, std::string_view payload)>;

    LogStreamParser() = default;

    // Feeds `bytes` into the parser. For every complete frame the parser
    // assembles from buffered + new input, `cb` is called exactly once.
    // Returns the number of complete frames emitted in this call.
    std::size_t feed(std::string_view bytes, const FrameCallback& cb);

    // True iff no partial frame (header or payload) is in the buffer.
    [[nodiscard]] bool empty() const noexcept { return buf_.empty(); }

    // Number of bytes currently buffered (useful for size-cap defences).
    [[nodiscard]] std::size_t buffered() const noexcept { return buf_.size(); }

private:
    std::string buf_;
};

}  // namespace acc::docker
