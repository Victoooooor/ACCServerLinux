// SPDX-License-Identifier: Apache-2.0

#include "db/repositories/users_repo.hpp"

#include <sqlite3.h>

#include <stdexcept>
#include <string>

namespace acc::db {

namespace {

// SQL kept as string-view constants so the prepare() call sites stay short
// and the SQL itself is greppable. We don't cache prepared statements per-
// Connection here — a request handler creates a Connection, runs a couple
// of queries, drops it. Preparing on every call costs O(microseconds);
// keeping a statement cache would introduce lifetime coupling we'd rather
// not pay for.

constexpr std::string_view kSqlInsert =
    "INSERT INTO users(username, password_hash, role, totp_secret, "
    "                  created_at, last_login) "
    "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";

constexpr std::string_view kSqlFindById =
    "SELECT id, username, password_hash, role, totp_secret, created_at, "
    "       last_login "
    "FROM users WHERE id = ?1;";

constexpr std::string_view kSqlFindByName =
    "SELECT id, username, password_hash, role, totp_secret, created_at, "
    "       last_login "
    "FROM users WHERE username = ?1;";

constexpr std::string_view kSqlUpdateLastLogin =
    "UPDATE users SET last_login = ?1 WHERE id = ?2;";

constexpr std::string_view kSqlDelete =
    "DELETE FROM users WHERE id = ?1;";

// Pull a User out of a row. Columns are positional and must match the
// SELECT list above. Centralised so all three find* variants share parser.
User parseUserRow(Statement& s)
{
    User u;
    u.id           = s.columnInt(0);
    u.username     = s.columnText(1);
    u.passwordHash = s.columnText(2);
    u.role         = roleFromString(s.columnText(3));
    u.totpSecret   = s.columnOptText(4);
    u.createdAt    = s.columnInt(5);
    u.lastLogin    = s.columnOptInt(6);
    return u;
}

}  // namespace

std::string_view roleToString(Role r) noexcept
{
    switch (r) {
        case Role::Admin:  return "admin";
        case Role::Mod:    return "mod";
        case Role::Viewer: return "viewer";
    }
    // Should be unreachable -- enum is closed -- but a default keeps the
    // compiler happy under -Wreturn-type and gives us a safe fallback if
    // someone bypasses the type system via reinterpret_cast.
    return "viewer";
}

Role roleFromString(std::string_view s)
{
    if (s == "admin")  return Role::Admin;
    if (s == "mod")    return Role::Mod;
    if (s == "viewer") return Role::Viewer;
    throw std::invalid_argument(
        "users_repo: unknown role string '" + std::string{s} + "'");
}

int64_t insertUser(Connection& c, const User& u)
{
    auto s = c.prepare(kSqlInsert);
    s.bindText  (1, u.username);
    s.bindText  (2, u.passwordHash);
    s.bindText  (3, roleToString(u.role));
    s.bindOptText(4, u.totpSecret);
    s.bindInt   (5, u.createdAt);
    s.bindOptInt(6, u.lastLogin);
    s.step();   // INSERT -> SQLITE_DONE; SqliteError on UNIQUE violation.
    return c.lastInsertRowid();
}

std::optional<User> findUserById(Connection& c, int64_t id)
{
    auto s = c.prepare(kSqlFindById);
    s.bindInt(1, id);
    if (!s.step()) return std::nullopt;
    return parseUserRow(s);
}

std::optional<User> findUserByUsername(Connection& c, std::string_view username)
{
    auto s = c.prepare(kSqlFindByName);
    s.bindText(1, username);
    if (!s.step()) return std::nullopt;
    return parseUserRow(s);
}

bool updateUserLastLogin(Connection& c, int64_t id, int64_t ts)
{
    auto s = c.prepare(kSqlUpdateLastLogin);
    s.bindInt(1, ts);
    s.bindInt(2, id);
    s.step();
    // sqlite3_changes is per-connection scoped and reflects the last
    // statement's row-count. Wrap it via the C API since Connection
    // doesn't currently expose a typed accessor (it'd be a one-liner).
    return sqlite3_changes(c.raw()) > 0;
}

bool deleteUser(Connection& c, int64_t id)
{
    auto s = c.prepare(kSqlDelete);
    s.bindInt(1, id);
    s.step();
    return sqlite3_changes(c.raw()) > 0;
}

}  // namespace acc::db
