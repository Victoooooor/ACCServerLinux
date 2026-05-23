// SPDX-License-Identifier: Apache-2.0
//
// audit_log table — append-only record of every state-changing action.
//
// Schema (see migrations/0001_initial.sql):
//   id       INTEGER PK AUTOINCREMENT
//   user_id  INTEGER REFERENCES users(id) ON DELETE SET NULL
//   action   TEXT    NOT NULL                     -- e.g. "instance.create"
//   resource TEXT    nullable                     -- e.g. "instance:abc"
//   ip       TEXT    nullable
//   ts       INTEGER NOT NULL                     -- unix epoch sec
//   details  TEXT    nullable                     -- JSON blob (free-form)
//
// `details` is stored as TEXT — we serialise a Json::Value at the API
// boundary so the caller can write structured context without worrying
// about column shape. Reading back returns the parsed Json::Value.

#pragma once

#include "db/connection.hpp"

#include <json/value.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace acc::db {

struct AuditEntry {
    int64_t                    id{0};
    std::optional<int64_t>     userId;            // null after user delete
    std::string                action;
    std::optional<std::string> resource;
    std::optional<std::string> ip;
    int64_t                    ts{0};
    Json::Value                details;            // null Value => store NULL

    friend bool operator==(const AuditEntry&,
                           const AuditEntry&) = default;
};

// Insert one entry. Returns the assigned rowid.
//
// `details` is serialised to a compact JSON string before persistence.
// A `null` Json::Value (default-constructed) maps to SQL NULL so empty
// audit entries don't waste a `"null"` literal.
int64_t insertAudit(Connection& c, const AuditEntry& e);

// Most-recent N entries (DESC by ts then by id for stability when many
// rows share the same epoch second).
[[nodiscard]] std::vector<AuditEntry> recentAudit(Connection& c, int limit);

// Entries touching a specific resource (e.g. "instance:abc"), most-recent
// first, capped at `limit`.
[[nodiscard]] std::vector<AuditEntry> auditByResource(Connection& c,
                                                     std::string_view resource,
                                                     int              limit);

// Filtered + paginated query for the /api/audit list endpoint. Any of the
// three filter arguments may be std::nullopt (== "no filter on this
// column"); the remaining ones are AND-combined. Results are ordered the
// same way recentAudit() orders them (ts DESC, id DESC for stable paging
// when many rows share the same epoch second). `offset` and `limit` are
// bound as SQL parameters so callers don't have to worry about injection —
// the handler clamps `limit` upstream.
[[nodiscard]] std::vector<AuditEntry> findAudit(
    Connection&                       c,
    const std::optional<std::string>& action,
    const std::optional<int64_t>&     userId,
    const std::optional<std::string>& resource,
    int                               limit,
    int                               offset);

// Total row count matching the same filter set as findAudit(). The UI uses
// this to render "page N of M" — making it filter-aware means the pager
// matches what the user is currently looking at rather than the size of
// the whole table.
[[nodiscard]] int64_t countAudit(
    Connection&                       c,
    const std::optional<std::string>& action,
    const std::optional<int64_t>&     userId,
    const std::optional<std::string>& resource);

}  // namespace acc::db
