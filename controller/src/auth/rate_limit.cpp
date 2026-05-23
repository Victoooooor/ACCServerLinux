// SPDX-License-Identifier: Apache-2.0

#include "auth/rate_limit.hpp"

#include "db/connection.hpp"
#include "db/repositories/login_attempts_repo.hpp"

#include <string>

namespace acc::auth {

namespace {

// We want a *failure-only* count for the window, but the existing repo
// helper countAttemptsSinceForIp() counts all (success + failure). Reach
// into the table directly for the failure-filtered count — this is the
// only place we need it, and adding a new public repo function for a
// single caller felt like surface bloat.
constexpr std::string_view kSqlCountFailures =
    "SELECT COUNT(*) FROM login_attempts "
    "WHERE ip = ?1 AND ts >= ?2 AND success = 0;";

int countFailuresSince(acc::db::Connection& c,
                       std::string_view     ip,
                       int64_t              sinceTs)
{
    auto s = c.prepare(kSqlCountFailures);
    s.bindText(1, ip);
    s.bindInt (2, sinceTs);
    if (!s.step()) {
        // COUNT(*) always yields one row; reaching here implies an internal
        // sqlite error step() didn't already throw — be safe and return 0.
        return 0;
    }
    return static_cast<int>(s.columnInt(0));
}

}  // namespace

LoginRateLimiter::LoginRateLimiter(acc::db::Connection& conn)
    : conn_{conn}, cfg_{}, clock_{realtimeClock()}
{
}

LoginRateLimiter::LoginRateLimiter(acc::db::Connection& conn,
                                   Config               cfg,
                                   ClockFn              clock)
    : conn_{conn}, cfg_{cfg}, clock_{std::move(clock)}
{
}

bool LoginRateLimiter::allow(std::string_view ip)
{
    // maxFailures == 0 is a special "no limit" mode — convenient for tests
    // and for operators who really want unlimited (e.g. local-only network).
    if (cfg_.maxFailures <= 0) return true;
    if (ip.empty())            return true;

    const int64_t now    = clock_();
    const int64_t since  = now - static_cast<int64_t>(cfg_.window.count());
    const int     fails  = countFailuresSince(conn_, ip, since);
    // Strictly less than: at exactly maxFailures the next attempt is denied.
    // Example: max=5 → 5 failures => deny, 4 failures => allow.
    return fails < cfg_.maxFailures;
}

void LoginRateLimiter::recordAttempt(std::string_view ip, bool success)
{
    acc::db::LoginAttempt a{};
    a.ip      = std::string{ip};
    a.ts      = clock_();
    a.success = success;
    (void)acc::db::insertLoginAttempt(conn_, a);
}

int LoginRateLimiter::currentFailures(std::string_view ip)
{
    const int64_t since = clock_() - static_cast<int64_t>(cfg_.window.count());
    return countFailuresSince(conn_, ip, since);
}

}  // namespace acc::auth
