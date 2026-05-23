// SPDX-License-Identifier: Apache-2.0
//
// sessions table — server-side session store backing HttpOnly cookies.
//
// Schema (see migrations/0001_initial.sql):
//   id         TEXT    PK            -- 128-bit random hex/base64
//   user_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE
//   created_at INTEGER NOT NULL      -- unix epoch sec
//   expires_at INTEGER NOT NULL      -- unix epoch sec
//   user_agent TEXT    nullable
//   ip         TEXT    nullable

#pragma once

#include "db/connection.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace acc::db {

struct Session {
    std::string                id;          // opaque random token
    int64_t                    userId{0};
    int64_t                    createdAt{0};
    int64_t                    expiresAt{0};
    std::optional<std::string> userAgent;
    std::optional<std::string> ip;

    friend bool operator==(const Session&, const Session&) = default;
};

// INSERT. The session id must be filled by the caller — this repo never
// generates tokens (caller picks the RNG / encoding).
void insertSession(Connection& c, const Session& s);

[[nodiscard]] std::optional<Session> findSessionById(Connection& c,
                                                    std::string_view id);

// Garbage-collect sessions whose expires_at <= now. Returns the count
// removed; safe to call from a periodic timer.
int deleteExpiredSessions(Connection& c, int64_t now);

// Force-logout: drop every session for a given user. Returns rows removed.
int deleteSessionsByUser(Connection& c, int64_t userId);

// Convenience: drop a single session by id (logout flow).
bool deleteSessionById(Connection& c, std::string_view id);

}  // namespace acc::db
