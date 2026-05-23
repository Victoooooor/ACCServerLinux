// SPDX-License-Identifier: Apache-2.0

#include "db/repositories/login_attempts_repo.hpp"

namespace acc::db {

namespace {

constexpr std::string_view kSqlInsert =
    "INSERT INTO login_attempts(ip, ts, success) VALUES (?1, ?2, ?3);";

constexpr std::string_view kSqlCount =
    "SELECT COUNT(*) FROM login_attempts WHERE ip = ?1 AND ts >= ?2;";

}  // namespace

int64_t insertLoginAttempt(Connection& c, const LoginAttempt& a)
{
    auto s = c.prepare(kSqlInsert);
    s.bindText(1, a.ip);
    s.bindInt (2, a.ts);
    s.bindInt (3, a.success ? 1 : 0);
    s.step();
    return c.lastInsertRowid();
}

int countAttemptsSinceForIp(Connection& c, std::string_view ip, int64_t sinceTs)
{
    auto s = c.prepare(kSqlCount);
    s.bindText(1, ip);
    s.bindInt (2, sinceTs);
    if (!s.step()) {
        // COUNT(*) always returns exactly one row -- this branch implies
        // an internal sqlite error that step() didn't already throw. Be
        // safe and report zero.
        return 0;
    }
    return static_cast<int>(s.columnInt(0));
}

}  // namespace acc::db
