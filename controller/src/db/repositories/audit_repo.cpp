// SPDX-License-Identifier: MIT

#include "db/repositories/audit_repo.hpp"

#include <json/reader.h>
#include <json/writer.h>

#include <sstream>
#include <string>

namespace acc::db {

namespace {

constexpr std::string_view kSqlInsert =
    "INSERT INTO audit_log(user_id, action, resource, ip, ts, details) "
    "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";

constexpr std::string_view kSqlRecent =
    "SELECT id, user_id, action, resource, ip, ts, details "
    "FROM audit_log "
    "ORDER BY ts DESC, id DESC "
    "LIMIT ?1;";

constexpr std::string_view kSqlByResource =
    "SELECT id, user_id, action, resource, ip, ts, details "
    "FROM audit_log "
    "WHERE resource = ?1 "
    "ORDER BY ts DESC, id DESC "
    "LIMIT ?2;";

// Single-line JSON serialiser. Compact output keeps row size down — the
// audit log is the chattiest table in the system.
std::string serializeCompact(const Json::Value& v)
{
    Json::StreamWriterBuilder b;
    b["indentation"]            = "";        // single-line, no whitespace
    b["enableYAMLCompatibility"] = false;
    return Json::writeString(b, v);
}

// Parse JSON text back to a Value. Empty / NULL TEXT becomes Json::null.
Json::Value parseDetails(std::optional<std::string> text)
{
    if (!text.has_value() || text->empty()) {
        return Json::Value{};   // null value
    }
    Json::CharReaderBuilder b;
    Json::Value             v;
    std::string             errs;
    std::istringstream      iss(*text);
    if (!Json::parseFromStream(b, iss, &v, &errs)) {
        // Corrupted audit row -- surface the raw text so it's debuggable
        // rather than silently swallowed. Audit data is forensic; lossy
        // recovery would defeat the purpose.
        Json::Value out;
        out["__corrupt__"] = *text;
        return out;
    }
    return v;
}

AuditEntry parseAuditRow(Statement& s)
{
    AuditEntry e;
    e.id       = s.columnInt(0);
    e.userId   = s.columnOptInt(1);
    e.action   = s.columnText(2);
    e.resource = s.columnOptText(3);
    e.ip       = s.columnOptText(4);
    e.ts       = s.columnInt(5);
    e.details  = parseDetails(s.columnOptText(6));
    return e;
}

}  // namespace

int64_t insertAudit(Connection& c, const AuditEntry& e)
{
    auto stmt = c.prepare(kSqlInsert);
    stmt.bindOptInt (1, e.userId);
    stmt.bindText   (2, e.action);
    stmt.bindOptText(3, e.resource);
    stmt.bindOptText(4, e.ip);
    stmt.bindInt    (5, e.ts);

    // Json::Value::isNull() catches both default-constructed (Value{}) and
    // explicit Json::nullValue. Store SQL NULL in that case so queries like
    // `WHERE details IS NULL` work without an unparsable "null" string.
    if (e.details.isNull()) {
        stmt.bindNull(6);
    } else {
        stmt.bindText(6, serializeCompact(e.details));
    }

    stmt.step();
    return c.lastInsertRowid();
}

std::vector<AuditEntry> recentAudit(Connection& c, int limit)
{
    auto stmt = c.prepare(kSqlRecent);
    stmt.bindInt(1, limit);

    std::vector<AuditEntry> out;
    out.reserve(static_cast<std::size_t>(limit));
    while (stmt.step()) {
        out.push_back(parseAuditRow(stmt));
    }
    return out;
}

std::vector<AuditEntry> auditByResource(Connection& c,
                                        std::string_view resource,
                                        int              limit)
{
    auto stmt = c.prepare(kSqlByResource);
    stmt.bindText(1, resource);
    stmt.bindInt (2, limit);

    std::vector<AuditEntry> out;
    out.reserve(static_cast<std::size_t>(limit));
    while (stmt.step()) {
        out.push_back(parseAuditRow(stmt));
    }
    return out;
}

}  // namespace acc::db
