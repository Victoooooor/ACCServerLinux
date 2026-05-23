// SPDX-License-Identifier: Apache-2.0

#include "auth/middleware.hpp"

#include "auth/session.hpp"
#include "db/connection.hpp"

#include <drogon/HttpAppFramework.h>

#include <json/value.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace acc::auth {

namespace {

// File-scope dependency holders. We use std::shared_ptr + mutex so a test
// can swap factories at runtime without racing with in-flight requests.
// The mutex is taken only when *swapping*; reads load a shared_ptr by
// copy under the lock and the request handler operates on the snapshot.
std::mutex                                       g_factoriesMu;
SessionManagerFactory                            g_sessionMgrFactory;
ConnectionFactory                                g_connFactory;

// Loaders that copy the current shared state out under the mutex. Hold
// the lock for the smallest possible window.
SessionManagerFactory currentSessionMgrFactory()
{
    std::lock_guard lock{g_factoriesMu};
    return g_sessionMgrFactory;
}
ConnectionFactory currentConnFactory()
{
    std::lock_guard lock{g_factoriesMu};
    return g_connFactory;
}

// Reusable JSON error builder. We accept a string_view but copy into a
// std::string for storage in Json::Value — the lifetime of the view from
// callers (string literals, etc.) is reliably longer than the call, but
// jsoncpp wants owning std::string anyway.
drogon::HttpResponsePtr makeError(drogon::HttpStatusCode code,
                                  std::string_view       message)
{
    Json::Value body;
    body["error"] = std::string{message};
    auto resp = drogon::HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(code);
    return resp;
}

// Shared body of all three filters.
//
// On the happy path:
//   1. Read the session cookie (HttpOnly only — never query params).
//   2. Validate it via SessionManager → fetch User.
//   3. Verify role meets `required` (Admin > Mod > Viewer).
//   4. Stash user fields into request attributes for the downstream handler.
//   5. Call fccb() (continue the chain).
//
// On any failure, call fcb(<error response>) and DO NOT call fccb()
// (Drogon's contract: if you respond, the chain terminates).
void runAuthFilter(const drogon::HttpRequestPtr&         req,
                   drogon::FilterCallback&&              fcb,
                   drogon::FilterChainCallback&&         fccb,
                   acc::db::Role                          required)
{
    // Defensive: if main() forgot to wire deps the filter must fail-closed.
    auto smFactory   = currentSessionMgrFactory();
    auto connFactory = currentConnFactory();
    if (!smFactory || !connFactory) {
        fcb(makeError(drogon::k500InternalServerError,
                      "auth subsystem not initialised"));
        return;
    }

    // Cookie lookup. Drogon returns "" if absent — same behaviour as a
    // present-but-empty cookie, which we also treat as 401.
    const std::string& cookieVal =
        req->getCookie(std::string{kSessionCookieName});
    if (cookieVal.empty()) {
        fcb(makeError(drogon::k401Unauthorized, "unauthenticated"));
        return;
    }

    // Per-request connection + session manager. We have to construct the
    // SessionManager here because it holds a Connection& reference.
    std::shared_ptr<acc::db::Connection> conn;
    std::optional<acc::db::User>         user;
    try {
        conn = connFactory();
        if (!conn) {
            fcb(makeError(drogon::k500InternalServerError,
                          "auth: connection factory returned null"));
            return;
        }
        // Construct a SessionManager pointed at our per-request connection.
        // The factory-supplied SessionManager would have its own connection
        // — but for transactional consistency we want the lookup to use the
        // same handle we'll hand to the route handler.
        SessionManager sm{*conn};
        user = sm.validate(cookieVal);
    } catch (const std::exception& ex) {
        LOG_WARN << "auth filter: validate() threw: " << ex.what();
        fcb(makeError(drogon::k500InternalServerError, "internal error"));
        return;
    }

    if (!user.has_value()) {
        fcb(makeError(drogon::k401Unauthorized, "unauthenticated"));
        return;
    }

    // Role check. The integer ranks (Admin=2, Mod=1, Viewer=0) make the
    // comparison a single int compare; we centralise the rank function
    // here so the ordering is in one place.
    auto rank = [](acc::db::Role r) -> int {
        switch (r) {
            case acc::db::Role::Admin:  return 2;
            case acc::db::Role::Mod:    return 1;
            case acc::db::Role::Viewer: return 0;
        }
        return -1;
    };
    if (rank(user->role) < rank(required)) {
        fcb(makeError(drogon::k403Forbidden, "forbidden"));
        return;
    }

    // Attach user info + connection to the request so handlers don't
    // re-do the lookup. attributes() returns a shared_ptr<Attributes>.
    auto attrs = req->attributes();
    attrs->insert(std::string{kAttrUserId},
                  std::any{static_cast<int64_t>(user->id)});
    attrs->insert(std::string{kAttrRole},
                  std::any{user->role});
    attrs->insert(std::string{kAttrUsername},
                  std::any{user->username});
    attrs->insert(std::string{kAttrConnection},
                  std::any{conn});

    fccb();
}

}  // namespace

void setAuthDependencies(SessionManagerFactory sessionMgrFactory,
                         ConnectionFactory     connFactory)
{
    std::lock_guard lock{g_factoriesMu};
    g_sessionMgrFactory = std::move(sessionMgrFactory);
    g_connFactory       = std::move(connFactory);
}

std::optional<int64_t> userIdFromRequest(const drogon::HttpRequestPtr& req)
{
    auto attrs = req->attributes();
    if (!attrs->find(std::string{kAttrUserId})) return std::nullopt;
    return attrs->get<int64_t>(std::string{kAttrUserId});
}

std::optional<acc::db::Role> roleFromRequest(const drogon::HttpRequestPtr& req)
{
    auto attrs = req->attributes();
    if (!attrs->find(std::string{kAttrRole})) return std::nullopt;
    return attrs->get<acc::db::Role>(std::string{kAttrRole});
}

std::optional<std::string> usernameFromRequest(const drogon::HttpRequestPtr& req)
{
    auto attrs = req->attributes();
    if (!attrs->find(std::string{kAttrUsername})) return std::nullopt;
    return attrs->get<std::string>(std::string{kAttrUsername});
}

std::shared_ptr<acc::db::Connection> connectionFromRequest(
    const drogon::HttpRequestPtr& req)
{
    auto attrs = req->attributes();
    if (!attrs->find(std::string{kAttrConnection})) return nullptr;
    return attrs->get<std::shared_ptr<acc::db::Connection>>(
        std::string{kAttrConnection});
}

drogon::HttpResponsePtr makeJsonError(drogon::HttpStatusCode code,
                                      std::string_view       message)
{
    return makeError(code, message);
}

// ---------------------------------------------------------------------------
// Filter implementations — each is a one-liner around runAuthFilter, with
// the role constant baked in.
// ---------------------------------------------------------------------------

void RequireAuth::doFilter(const drogon::HttpRequestPtr&  req,
                           drogon::FilterCallback&&       fcb,
                           drogon::FilterChainCallback&&  fccb)
{
    runAuthFilter(req, std::move(fcb), std::move(fccb),
                  acc::db::Role::Viewer);
}

void RequireMod::doFilter(const drogon::HttpRequestPtr&   req,
                          drogon::FilterCallback&&        fcb,
                          drogon::FilterChainCallback&&   fccb)
{
    runAuthFilter(req, std::move(fcb), std::move(fccb),
                  acc::db::Role::Mod);
}

void RequireAdmin::doFilter(const drogon::HttpRequestPtr& req,
                            drogon::FilterCallback&&      fcb,
                            drogon::FilterChainCallback&& fccb)
{
    runAuthFilter(req, std::move(fcb), std::move(fccb),
                  acc::db::Role::Admin);
}

}  // namespace acc::auth
