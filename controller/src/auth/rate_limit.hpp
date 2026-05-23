// SPDX-License-Identifier: Apache-2.0
//
// Per-IP login rate limiter.
//
// Backed by the existing `login_attempts` table — the DB is the source of
// truth, and the (ip, ts) index supports the range scan cheaply. We use a
// **sliding window** model: a request is allowed iff the count of
// *failed* attempts from that IP in the last `window` seconds is strictly
// less than `maxFailures`. Successful attempts do NOT contribute to the
// fail counter — once an IP authenticates correctly we no longer want to
// punish further attempts from the same NAT-shared IP.
//
// Architecturally we considered a pure in-memory token bucket but rejected
// it: a controller restart would reset the bucket, allowing a brief but
// unbounded burst on every restart. The DB-backed window survives restarts
// and gives operators a forensic trail (you can answer "which IPs hammered
// us at 02:00 last Tuesday?" via a single SQL query against the same table).
//
// Defaults: 5 failures / 5 minutes — matches the architecture.md spec
// ("Rate limit on login (per-IP token bucket)") and OWASP's recommendation
// of "between 5 and 10" for IP-keyed login limits.

#pragma once

#include "auth/session.hpp"  // ClockFn / realtimeClock

#include <chrono>
#include <cstdint>
#include <string_view>

namespace acc::db {
class Connection;
}

namespace acc::auth {

class LoginRateLimiter {
public:
    struct Config {
        // Maximum number of *failed* attempts an IP may accumulate inside
        // `window` before subsequent attempts are denied. Set to 0 to
        // disable rate limiting (useful for tests, never in production).
        int                  maxFailures{5};
        // Sliding window length. Older attempts are ignored for the
        // allow() check (the row stays in the audit table for forensics).
        std::chrono::seconds window{std::chrono::minutes{5}};
    };

    // Overload pair: dependency-only ctor uses Config{} defaults; the
    // full ctor takes an explicit Config + clock. We avoid a default
    // argument referencing Config{} because the compiler needs the
    // inner type's default initialisers fully visible *before* the
    // outer member function declaration that references them, which
    // breaks if Config is nested inside the same class.
    explicit LoginRateLimiter(acc::db::Connection& conn);
    LoginRateLimiter(acc::db::Connection& conn,
                     Config               cfg,
                     ClockFn              clock = realtimeClock());

    // Returns true iff the IP is below the failure threshold. Reads-only —
    // does not record the current attempt; the caller invokes
    // recordAttempt() *after* the login flow concludes so we know whether
    // it was a success or a failure.
    //
    // An empty `ip` always returns true: the caller couldn't determine the
    // client address, and we don't want to drop legitimate localhost traffic
    // because of a misconfigured reverse proxy. The audit trail will still
    // record the empty string and an operator can grep for it.
    [[nodiscard]] bool allow(std::string_view ip);

    // Persist this attempt. Called *after* the login flow (so the result
    // is known) and unconditionally — successes also go in the table so
    // operators can graph "5xx login failures vs 2xx logins per IP".
    void recordAttempt(std::string_view ip, bool success);

    // Test introspection: how many failed attempts the limiter currently
    // counts for `ip` in its window. Exposed because tests benefit from
    // asserting the exact count rather than just allow()/deny() polarity.
    [[nodiscard]] int currentFailures(std::string_view ip);

    [[nodiscard]] const Config& config() const noexcept { return cfg_; }

private:
    acc::db::Connection& conn_;
    Config               cfg_;
    ClockFn              clock_;
};

}  // namespace acc::auth
