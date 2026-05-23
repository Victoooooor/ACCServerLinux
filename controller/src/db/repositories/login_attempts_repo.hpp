// SPDX-License-Identifier: Apache-2.0
//
// login_attempts table — per-IP attempt log for rate-limiting.
//
// Schema (see migrations/0001_initial.sql):
//   id      INTEGER PK AUTOINCREMENT
//   ip      TEXT    NOT NULL
//   ts      INTEGER NOT NULL   -- unix epoch sec
//   success INTEGER NOT NULL   -- 0 = failed, 1 = succeeded
//   INDEX idx_login_attempts_ip_ts(ip, ts)
//
// Usage:
//   * After every login attempt (success or failure), call insertLoginAttempt().
//   * Before issuing a session, call countAttemptsSinceForIp(ip, now-window)
//     and reject if the count exceeds a threshold.
//
// The (ip, ts) composite index supports the range scan on the read path
// cheaply, so callers don't need to keep a separate in-memory rate-limit
// bucket — the DB is the source of truth.

#pragma once

#include "db/connection.hpp"

#include <cstdint>
#include <string_view>

namespace acc::db {

struct LoginAttempt {
    int64_t     id{0};
    std::string ip;
    int64_t     ts{0};
    bool        success{false};

    friend bool operator==(const LoginAttempt&,
                           const LoginAttempt&) = default;
};

// INSERT. Returns rowid.
int64_t insertLoginAttempt(Connection& c, const LoginAttempt& a);

// Counts attempts from `ip` with ts >= sinceTs. Both success and failure
// attempts count -- the rate-limiter cares about request volume from an
// IP, not just failures (a flood of "successes" is also abnormal).
[[nodiscard]] int countAttemptsSinceForIp(Connection& c,
                                          std::string_view ip,
                                          int64_t          sinceTs);

}  // namespace acc::db
