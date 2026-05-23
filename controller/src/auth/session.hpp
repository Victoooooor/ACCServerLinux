// SPDX-License-Identifier: Apache-2.0
//
// Session lifecycle on top of the SessionsRepo.
//
// Architectural notes:
//   * Session IDs are 256-bit cryptographically-random tokens, hex-encoded
//     to 64 ASCII chars. Sourced from OpenSSL's RAND_bytes (which itself
//     pulls from /dev/urandom on Linux). 256 bits gives us a generous
//     collision margin: by the birthday bound, you'd need ~2^128 active
//     sessions before a collision is likely. We are not those numbers.
//   * The SessionManager wraps a SessionsRepo + a clock function. The
//     clock injection seam exists so tests can drive expiry deterministi-
//     cally without touching std::chrono::system_clock.
//   * `validate()` returns the User (looked up via the supplied UsersRepo)
//     rather than just the session, because every caller needs both. We
//     hide the join behind one call so handlers don't reach into the DB.
//   * No in-memory session cache: sessions live in SQLite (single source
//     of truth). The DB is on the same host, queries are sub-millisecond,
//     and a cache would just smuggle in invalidation bugs (revoke on one
//     thread must be visible to validate on another, immediately).

#pragma once

#include "db/repositories/sessions_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace acc::db {
class Connection;
}

namespace acc::auth {

// Generate a fresh 256-bit random session id, hex-encoded to a 64-char
// lowercase string. Throws std::runtime_error on RAND_bytes failure
// (extremely unlikely on a healthy Linux box; means /dev/urandom is
// broken — and at that point we cannot safely mint sessions anyway).
[[nodiscard]] std::string generateSessionId();

// A `now()` function that returns unix epoch seconds. Injected so tests can
// step time manually; production uses std::chrono::system_clock::now() via
// the helper realtimeClock().
using ClockFn = std::function<int64_t()>;

// Returns the wall-clock seconds-since-epoch ClockFn used by production code.
[[nodiscard]] ClockFn realtimeClock();

class SessionManager {
public:
    // The manager holds *references* to the Connection and the clock. The
    // Connection must outlive every call (it's typically a per-request
    // handle or a shared per-thread connection); the manager itself is
    // cheap to construct and intended to be created on demand.
    SessionManager(acc::db::Connection& conn, ClockFn clock = realtimeClock());

    // Mint a fresh session. Generates the id, computes expires_at as
    // now() + ttl, inserts, returns the full Session struct (the id is the
    // value the caller will put into a Set-Cookie header).
    //
    // Default ttl matches architecture.md's "24h" target. Callers can pass
    // a shorter window for "remember me unchecked" flows, longer for API
    // tokens (none yet, but the seam is there).
    [[nodiscard]] acc::db::Session create(
        int64_t                                userId,
        std::optional<std::string>             userAgent,
        std::optional<std::string>             ip,
        std::chrono::seconds                   ttl
            = std::chrono::seconds{24 * 60 * 60});

    // Look up `sessionId` and return the owning user iff the session
    // exists *and* is not expired *and* the user still exists. Returns
    // std::nullopt for any failure mode; callers must treat that as 401.
    //
    // We also pass the UsersRepo's Connection in (the same `conn` from
    // construction); the users lookup is a fresh query so a deleted user
    // cannot extend an authenticated session past the user.delete call.
    [[nodiscard]] std::optional<acc::db::User> validate(
        std::string_view sessionId);

    // Drop one session (logout flow).
    void revoke(std::string_view sessionId);

    // Drop *every* session for the given user (e.g. on password change,
    // role downgrade, or "log out everywhere"). Returns the count removed.
    int revokeAllForUser(int64_t userId);

    // Garbage-collect expired sessions. Returns the count removed. Safe to
    // invoke from a periodic timer; idempotent under concurrent calls.
    int sweepExpired();

private:
    acc::db::Connection& conn_;
    ClockFn              clock_;
};

}  // namespace acc::auth
