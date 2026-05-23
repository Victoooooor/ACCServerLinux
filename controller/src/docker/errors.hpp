// SPDX-License-Identifier: Apache-2.0
//
// Error hierarchy for the Docker Engine API client.
//
// Design:
//   * `DockerError` is the base for every failure originating in this module.
//     It carries the upstream HTTP status code and the raw response body so
//     callers can build useful diagnostics (the body is typically a JSON
//     envelope `{"message": "..."}` per Docker's spec) without us having to
//     pre-parse and discard structure.
//   * Specific subclasses pin status semantics that callers branch on:
//        404 -> DockerNotFound      (container/image gone, idempotent delete)
//        409 -> DockerConflict      (already started, can't remove running)
//        5xx -> DockerServerError   (daemon misbehaving — caller should retry)
//   * `DockerTransportError` covers the "no HTTP exchange happened" case
//     (DNS failure, connection refused, timeout). Status code is 0 and the
//     body holds a short human-readable reason from the underlying client.
//
// Why subclasses instead of an `enum class` discriminant: callers can write
//   catch (const DockerNotFound&) { /* treat delete as success */ }
// which is clearer at the call-site than switch-on-int and lets us extend
// the hierarchy without breaking existing exception handlers.

#pragma once

#include <stdexcept>
#include <string>
#include <utility>

namespace acc::docker {

class DockerError : public std::runtime_error {
public:
    DockerError(int statusCode, std::string body, const std::string& message)
        : std::runtime_error(message)
        , statusCode_(statusCode)
        , body_(std::move(body)) {}

    // Status code returned by the Docker daemon (or socket-proxy). Zero
    // means no HTTP response was received — see DockerTransportError.
    [[nodiscard]] int statusCode() const noexcept { return statusCode_; }

    // Raw response body. Usually JSON-encoded `{"message": "<reason>"}` per
    // Docker's API spec, but treat as opaque bytes — we do not require it
    // to parse.
    [[nodiscard]] const std::string& body() const noexcept { return body_; }

private:
    int         statusCode_;
    std::string body_;
};

// 404 — resource not present. For `removeContainer`, callers usually treat
// this as success (the goal state is already achieved).
class DockerNotFound : public DockerError {
public:
    DockerNotFound(std::string body, const std::string& message)
        : DockerError(404, std::move(body), message) {}
};

// 409 — request conflicts with current state (e.g. removing a running
// container without `force=true`, starting an already-started container).
class DockerConflict : public DockerError {
public:
    DockerConflict(std::string body, const std::string& message)
        : DockerError(409, std::move(body), message) {}
};

// 5xx — daemon-side failure. Typically transient and worth a retry with
// backoff. The exact status code is preserved on the base class.
class DockerServerError : public DockerError {
public:
    DockerServerError(int statusCode, std::string body,
                      const std::string& message)
        : DockerError(statusCode, std::move(body), message) {}
};

// No HTTP exchange completed (DNS failure, connection refused, timeout,
// TLS error). statusCode() is 0; body() carries a short human-readable
// reason. Separate type so callers can distinguish "daemon said no" from
// "couldn't reach the daemon at all".
class DockerTransportError : public DockerError {
public:
    explicit DockerTransportError(const std::string& message)
        : DockerError(0, {}, message) {}
};

}  // namespace acc::docker
