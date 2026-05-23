// SPDX-License-Identifier: Apache-2.0

#include "db/repositories/sessions_repo.hpp"

#include <sqlite3.h>

namespace acc::db {

namespace {

constexpr std::string_view kSqlInsert =
    "INSERT INTO sessions(id, user_id, created_at, expires_at, "
    "                     user_agent, ip) "
    "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";

constexpr std::string_view kSqlFindById =
    "SELECT id, user_id, created_at, expires_at, user_agent, ip "
    "FROM sessions WHERE id = ?1;";

constexpr std::string_view kSqlDeleteExpired =
    "DELETE FROM sessions WHERE expires_at <= ?1;";

constexpr std::string_view kSqlDeleteByUser =
    "DELETE FROM sessions WHERE user_id = ?1;";

constexpr std::string_view kSqlDeleteById =
    "DELETE FROM sessions WHERE id = ?1;";

Session parseSessionRow(Statement& s)
{
    Session out;
    out.id        = s.columnText(0);
    out.userId    = s.columnInt(1);
    out.createdAt = s.columnInt(2);
    out.expiresAt = s.columnInt(3);
    out.userAgent = s.columnOptText(4);
    out.ip        = s.columnOptText(5);
    return out;
}

}  // namespace

void insertSession(Connection& c, const Session& s)
{
    auto stmt = c.prepare(kSqlInsert);
    stmt.bindText  (1, s.id);
    stmt.bindInt   (2, s.userId);
    stmt.bindInt   (3, s.createdAt);
    stmt.bindInt   (4, s.expiresAt);
    stmt.bindOptText(5, s.userAgent);
    stmt.bindOptText(6, s.ip);
    stmt.step();
}

std::optional<Session> findSessionById(Connection& c, std::string_view id)
{
    auto stmt = c.prepare(kSqlFindById);
    stmt.bindText(1, id);
    if (!stmt.step()) return std::nullopt;
    return parseSessionRow(stmt);
}

int deleteExpiredSessions(Connection& c, int64_t now)
{
    auto stmt = c.prepare(kSqlDeleteExpired);
    stmt.bindInt(1, now);
    stmt.step();
    return sqlite3_changes(c.raw());
}

int deleteSessionsByUser(Connection& c, int64_t userId)
{
    auto stmt = c.prepare(kSqlDeleteByUser);
    stmt.bindInt(1, userId);
    stmt.step();
    return sqlite3_changes(c.raw());
}

bool deleteSessionById(Connection& c, std::string_view id)
{
    auto stmt = c.prepare(kSqlDeleteById);
    stmt.bindText(1, id);
    stmt.step();
    return sqlite3_changes(c.raw()) > 0;
}

}  // namespace acc::db
