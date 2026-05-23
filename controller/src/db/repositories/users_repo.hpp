// SPDX-License-Identifier: Apache-2.0
//
// users table — CRUD repository.
//
// Schema (see migrations/0001_initial.sql):
//   id            INTEGER PK AUTOINCREMENT
//   username      TEXT    UNIQUE NOT NULL
//   password_hash TEXT    NOT NULL                 -- bcrypt cost 12
//   role          TEXT    CHECK in ('admin','mod','viewer')
//   totp_secret   TEXT    nullable
//   created_at    INTEGER NOT NULL (unix epoch sec)
//   last_login    INTEGER nullable                 -- unix epoch sec
//
// Conventions across repositories:
//   * `findX()` returns std::optional<T>; not-found is *not* an exception.
//   * `insert()` returns the assigned row-id (filling User::id is the
//      caller's responsibility, by design — we don't mutate the input).
//   * Constraint violations (duplicate username, bad role) throw
//      SqliteError; the calling layer maps to HTTP 409 / 400.

#pragma once

#include "db/connection.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace acc::db {

enum class Role { Admin, Mod, Viewer };

// String <-> enum mapping. Both helpers are case-sensitive — the column
// CHECK constraint in SQL uses lowercase, so we do too. `roleFromString`
// throws std::invalid_argument on an unknown value rather than returning
// optional, because hitting that branch always means data corruption.
[[nodiscard]] std::string_view roleToString(Role r) noexcept;
[[nodiscard]] Role             roleFromString(std::string_view s);

struct User {
    int64_t                    id{0};        // 0 == not-yet-persisted
    std::string                username;
    std::string                passwordHash;
    Role                       role{Role::Viewer};
    std::optional<std::string> totpSecret;
    int64_t                    createdAt{0}; // unix epoch seconds
    std::optional<int64_t>     lastLogin;

    friend bool operator==(const User&, const User&) = default;
};

// Insert a new user. Returns the auto-assigned rowid. Throws SqliteError
// on UNIQUE violation (duplicate username) — see `SqliteError::code()`,
// which will be SQLITE_CONSTRAINT (19).
int64_t insertUser(Connection& c, const User& u);

[[nodiscard]] std::optional<User> findUserById(Connection& c, int64_t id);

[[nodiscard]] std::optional<User> findUserByUsername(Connection& c,
                                                    std::string_view username);

// Update last_login to `ts`. No-op (returns false) if id doesn't exist.
bool updateUserLastLogin(Connection& c, int64_t id, int64_t ts);

// Delete by id. Returns true if a row was actually removed.
bool deleteUser(Connection& c, int64_t id);

}  // namespace acc::db
