// SPDX-License-Identifier: Apache-2.0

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

namespace {

// Build a WHERE clause containing only the active filters. We always emit
// `?1 IS NULL OR <col> = ?1`-style fragments so the SQL string is stable
// (improves prepared-statement cache behaviour) and the bound parameter
// indices are positional + predictable regardless of which filters are
// active. SQLite short-circuits the `?N IS NULL` half when the bind is
// non-null, so this costs nothing at runtime vs dynamically composing the
// WHERE — and it keeps the SQL strictly parameterised, with no string
// concatenation paths to audit.
constexpr std::string_view kSqlFindWhere =
    " WHERE (?1 IS NULL OR action   = ?1)"
    "   AND (?2 IS NULL OR user_id  = ?2)"
    "   AND (?3 IS NULL OR resource = ?3)";

constexpr std::string_view kSqlFindSelect =
    "SELECT id, user_id, action, resource, ip, ts, details "
    "FROM audit_log";

constexpr std::string_view kSqlFindOrderLimit =
    " ORDER BY ts DESC, id DESC LIMIT ?4 OFFSET ?5;";

constexpr std::string_view kSqlCountSelect =
    "SELECT COUNT(*) FROM audit_log";

// Compose the SELECT / COUNT once at TU-init time. std::string here so the
// concatenation runs in static-init, not on every call.
const std::string kSqlFind =
    std::string{kSqlFindSelect} + std::string{kSqlFindWhere}
    + std::string{kSqlFindOrderLimit};
const std::string kSqlCount =
    std::string{kSqlCountSelect} + std::string{kSqlFindWhere} + ";";

// Bind the three optional filter parameters at indices 1..3. Centralised
// so findAudit() and countAudit() can't drift out of sync.
void bindFilters(Statement&                       s,
                 const std::optional<std::string>& action,
                 const std::optional<int64_t>&     userId,
                 const std::optional<std::string>& resource)
{
    s.bindOptText(1, action);
    s.bindOptInt (2, userId);
    s.bindOptText(3, resource);
}

}  // namespace

std::vector<AuditEntry> findAudit(
    Connection&                       c,
    const std::optional<std::string>& action,
    const std::optional<int64_t>&     userId,
    const std::optional<std::string>& resource,
    int                               limit,
    int                               offset)
{
    auto stmt = c.prepare(kSqlFind);
    bindFilters(stmt, action, userId, resource);
    stmt.bindInt(4, limit);
    stmt.bindInt(5, offset);

    std::vector<AuditEntry> out;
    out.reserve(static_cast<std::size_t>(limit > 0 ? limit : 0));
    while (stmt.step()) {
        out.push_back(parseAuditRow(stmt));
    }
    return out;
}

int64_t countAudit(
    Connection&                       c,
    const std::optional<std::string>& action,
    const std::optional<int64_t>&     userId,
    const std::optional<std::string>& resource)
{
    auto stmt = c.prepare(kSqlCount);
    bindFilters(stmt, action, userId, resource);
    if (!stmt.step()) return 0;
    return stmt.columnInt(0);
}

}  // namespace acc::db
