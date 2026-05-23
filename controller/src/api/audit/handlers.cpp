// SPDX-License-Identifier: Apache-2.0

#include "api/audit/handlers.hpp"

#include "api/audit/dto.hpp"

#include "auth/middleware.hpp"

#include "db/connection.hpp"
#include "db/repositories/audit_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/utils/coroutine.h>

#include <json/value.h>
#include <trantor/utils/Logger.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace acc::api::audit {

namespace {

// -------------------------------------------------------------------------
// Helpers
// -------------------------------------------------------------------------

drogon::HttpResponsePtr makeError(drogon::HttpStatusCode code,
                                  std::string_view       message)
{
    return acc::auth::makeJsonError(code, message);
}

drogon::HttpResponsePtr jsonResponse(drogon::HttpStatusCode code,
                                     const Json::Value&     body)
{
    auto resp = drogon::HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(code);
    return resp;
}

// Read a query string parameter, returning nullopt if absent OR empty.
// Empty-string semantics match the frontend: when the user clears the
// filter input it sends `?action=` and the handler treats that the same as
// the parameter being absent. (URLSearchParams.set('', v) drops the key,
// but defensive coding here keeps the contract loose.)
std::optional<std::string> queryString(const drogon::HttpRequestPtr& req,
                                       const std::string&            key)
{
    const auto& v = req->getParameter(key);
    if (v.empty()) return std::nullopt;
    return v;
}

// Parse a decimal int64 from the query string. nullopt on absent / empty /
// non-numeric — the handler treats parse failure as "filter not applied"
// rather than 400-ing, because the alternative (rejecting `?user=foo`)
// would surprise a future frontend that wires the field as a free-text
// search before the backend supports usernames natively.
std::optional<int64_t> queryInt64(const drogon::HttpRequestPtr& req,
                                  const std::string&            key)
{
    const auto& v = req->getParameter(key);
    if (v.empty()) return std::nullopt;
    errno = 0;
    char*    end = nullptr;
    const long long parsed = std::strtoll(v.c_str(), &end, 10);
    if (errno != 0 || end == v.c_str() || *end != '\0') {
        return std::nullopt;
    }
    return static_cast<int64_t>(parsed);
}

// Same for int (limit/offset). Clamped at the call site.
std::optional<int> queryInt(const drogon::HttpRequestPtr& req,
                            const std::string&            key)
{
    auto v = queryInt64(req, key);
    if (!v.has_value()) return std::nullopt;
    // Cap at INT_MAX in either direction so the downstream clamp can use
    // int arithmetic without UB.
    if (*v < std::numeric_limits<int>::min()) return std::numeric_limits<int>::min();
    if (*v > std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
    return static_cast<int>(*v);
}

// Pull request-scoped Connection. Returns nullptr if the request didn't
// flow through the auth filters (which should never happen for routes
// gated behind RequireAdmin — defensive check only).
std::shared_ptr<acc::db::Connection> connFromReq(
    const drogon::HttpRequestPtr& req)
{
    return acc::auth::connectionFromRequest(req);
}

// Build a small in-handler cache mapping user_id -> username so we don't
// re-hit the users table once per row when many entries share the same
// actor (the common case for an audit page filtered to one user). Misses
// are recorded as nullopt; we don't try to retry.
class UsernameLookup {
public:
    explicit UsernameLookup(acc::db::Connection& c) : c_{c} {}

    std::optional<std::string> get(int64_t userId)
    {
        auto it = cache_.find(userId);
        if (it != cache_.end()) return it->second;
        std::optional<std::string> name;
        if (auto u = acc::db::findUserById(c_, userId)) {
            name = u->username;
        }
        cache_.emplace(userId, name);
        return name;
    }

private:
    acc::db::Connection&                                  c_;
    std::unordered_map<int64_t, std::optional<std::string>> cache_;
};

// Convert a DB row + the username lookup into the wire DTO. Kept separate
// from the SQL layer so the repository tests can stay independent of the
// JSON envelope.
AuditEntryDto rowToDto(const acc::db::AuditEntry& e,
                       UsernameLookup&            users)
{
    AuditEntryDto dto;
    dto.id       = e.id;
    dto.userId   = e.userId;
    dto.action   = e.action;
    dto.resource = e.resource;
    dto.ip       = e.ip;
    dto.ts       = e.ts;
    dto.details  = e.details;
    if (e.userId.has_value()) {
        dto.username = users.get(*e.userId);
    }
    return dto;
}

// =========================================================================
// Handler body
// =========================================================================

drogon::Task<drogon::HttpResponsePtr> doList(drogon::HttpRequestPtr req)
{
    auto conn = connFromReq(req);
    if (!conn) {
        // Shouldn't happen — RequireAdmin attaches one — but log it and
        // 500 rather than dereferencing null.
        LOG_ERROR << "/api/audit: no per-request connection attached";
        co_return makeError(drogon::k500InternalServerError,
                            "server misconfiguration");
    }

    AuditQuery q;
    q.action   = queryString(req, "action");
    q.userId   = queryInt64 (req, "user");
    q.resource = queryString(req, "resource");

    // Hard cap on page size. Anything larger gets silently clamped — the
    // alternative (400ing) would surprise a UI that didn't read the spec.
    int limit = queryInt(req, "limit").value_or(20);
    if (limit < 1)         limit = 1;
    if (limit > kMaxLimit) limit = kMaxLimit;
    q.limit = limit;

    int offset = queryInt(req, "offset").value_or(0);
    if (offset < 0) offset = 0;
    q.offset = offset;

    try {
        auto rows = acc::db::findAudit(
            *conn, q.action, q.userId, q.resource, q.limit, q.offset);
        const auto total = acc::db::countAudit(
            *conn, q.action, q.userId, q.resource);

        UsernameLookup users{*conn};

        AuditListResponse out;
        out.total = total;
        out.entries.reserve(rows.size());
        for (const auto& row : rows) {
            out.entries.push_back(rowToDto(row, users));
        }
        co_return jsonResponse(drogon::k200OK, out.toJson());
    } catch (const std::exception& ex) {
        LOG_WARN << "/api/audit: " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            "could not list audit entries");
    }
}

}  // namespace

void registerAuditRoutes(drogon::HttpAppFramework& app, Dependencies /*deps*/)
{
    // GET /api/audit — admin only.
    //
    // The handler doesn't capture any per-call dependency: the per-request
    // Connection comes from the auth filter, and the repo layer is plain
    // free functions today. If we promote AuditRepo / UsersRepo to classes
    // later, capture them by value from `deps` here.
    app.registerHandlerViaRegex(
        R"(^/api/audit/?$)",
        [](drogon::HttpRequestPtr req)
            -> drogon::Task<drogon::HttpResponsePtr> {
            co_return co_await doList(req);
        },
        {drogon::Get, "acc::auth::RequireAdmin"});
}

}  // namespace acc::api::audit
