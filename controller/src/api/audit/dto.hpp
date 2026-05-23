// SPDX-License-Identifier: Apache-2.0
//
// Request / response DTOs for the /api/audit list endpoint.
//
// Wire shape matches what `web/src/api/audit.ts` decodes today:
//   GET /api/audit?action=&user=&resource=&limit=&offset=
//     -> 200 { entries: AuditEntry[], total: number }
//
// Auth is admin-only (architecture.md §"Audit log") — the handler enforces
// the role check via the RequireAdmin filter, so the DTO layer itself has
// no notion of identity. It just shuffles bytes between the SQL row and
// the JSON envelope.
//
// We deliberately do *not* expose query-string parsing here: that lives in
// the handler so the DTO stays a value type with no Drogon dependency.

#pragma once

#include <json/value.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace acc::api::audit {

// ---------------------------------------------------------------------------
// Request: GET /api/audit
// ---------------------------------------------------------------------------
//
// Every filter field is optional; the absence of one means "no filter on
// that column" (the SQL layer treats nullopt as a no-op AND clause).
//
// `userId` is numeric to match the audit_log.user_id column type — the
// frontend hands the string in, the handler decodes it. Empty strings are
// treated as nullopt.
//
// `limit` and `offset` carry hard defaults so an unparameterised request
// still returns something sensible. The handler clamps `limit` to
// [1, kMaxLimit] before calling the repo — the DTO itself accepts any
// non-negative value so dto-level tests stay decoupled from the cap.
struct AuditQuery {
    std::optional<std::string> action;
    std::optional<int64_t>     userId;
    std::optional<std::string> resource;
    int                        limit{20};
    int                        offset{0};

    friend bool operator==(const AuditQuery&,
                           const AuditQuery&) = default;
};

// Maximum page size the handler will honour. Matches the doc-stated cap of
// 200 in the spec — anything larger gets silently clamped down. Centralised
// so the test and the handler can't disagree.
inline constexpr int kMaxLimit = 200;

// ---------------------------------------------------------------------------
// Response: one audit row, with the user joined to its username.
// ---------------------------------------------------------------------------
//
// `username` is *optional* not because the user table is missing the row,
// but because `user_id` itself is nullable (the FK is ON DELETE SET NULL).
// We render JSON null in either case — the SPA treats null as "anonymous"
// or "deleted user".
//
// `details` is a Json::Value so structured context survives the trip — the
// audit_log table stores it as a TEXT JSON blob and the repository parses
// back to a Value on read. Rendering it inline (rather than as a string)
// lets the SPA pretty-print it without re-parsing.
struct AuditEntryDto {
    int64_t                    id{0};
    std::optional<int64_t>     userId;
    std::optional<std::string> username;
    std::string                action;
    std::optional<std::string> resource;
    std::optional<std::string> ip;
    int64_t                    ts{0};
    Json::Value                details;

    [[nodiscard]] Json::Value toJson() const
    {
        Json::Value j(Json::objectValue);
        j["id"]     = static_cast<Json::Int64>(id);
        // Optional fields render as JSON null when unset so the SPA can
        // discriminate "no user" from "user 0" or "deleted user".
        if (userId.has_value()) {
            j["userId"] = static_cast<Json::Int64>(*userId);
        } else {
            j["userId"] = Json::Value();
        }
        if (username.has_value()) {
            j["username"] = *username;
        } else {
            j["username"] = Json::Value();
        }
        j["action"] = action;
        if (resource.has_value()) {
            j["resource"] = *resource;
        } else {
            j["resource"] = Json::Value();
        }
        if (ip.has_value()) {
            j["ip"] = *ip;
        } else {
            j["ip"] = Json::Value();
        }
        j["ts"]      = static_cast<Json::Int64>(ts);
        j["details"] = details;     // pass through (already a Value)
        return j;
    }
};

// ---------------------------------------------------------------------------
// Response envelope: GET /api/audit
// ---------------------------------------------------------------------------
//
// `total` is the filtered count (matches what the UI is currently showing
// in its pager). An unfiltered total would surprise users who type into
// the filter box and see "page 1 of 47" not change.
struct AuditListResponse {
    std::vector<AuditEntryDto> entries;
    int64_t                    total{0};

    [[nodiscard]] Json::Value toJson() const
    {
        Json::Value arr(Json::arrayValue);
        for (const auto& e : entries) arr.append(e.toJson());
        Json::Value j(Json::objectValue);
        j["entries"] = std::move(arr);
        j["total"]   = static_cast<Json::Int64>(total);
        return j;
    }
};

}  // namespace acc::api::audit
