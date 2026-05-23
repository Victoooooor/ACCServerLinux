// SPDX-License-Identifier: Apache-2.0
//
// Drogon HTTP filters for authentication + role enforcement.
//
// Why three concrete classes (RequireAuth, RequireMod, RequireAdmin) instead
// of one templated filter parameterised by required role?
//
//   Drogon's filter registration uses its DrObject reflection system, which
//   requires each filter type to have a unique static class-name string the
//   framework can look up by literal name when parsing HttpConstraint
//   entries on routes. A class template would either need explicit
//   instantiations per role (boilerplate-equivalent to writing the three
//   subclasses anyway) OR a custom DrObject specialisation per
//   instantiation — both more invasive than just having three small
//   subclasses that share a common helper. Three classes mirrors the
//   accweb auth tiers (admin/mod/viewer) and reads more idiomatically at
//   the route registration site: `{drogon::Post, "RequireAdmin"}` is
//   self-documenting in the call site, which is exactly the property the
//   accweb audit highlighted as missing in its `mod := api.Group("")`
//   chain.
//
// Request-context attachment:
//   On a successful auth check, the filter stores the resolved User in the
//   request's `attributes()` map under the keys exported below. Handlers
//   read it via the same keys — that keeps the filter -> handler contract
//   in one header rather than a magic string in two places.
//
// Cookie handling (security audit §5, §7, §10 lineage):
//   * ONLY HttpOnly cookie value `acc_controller_session` is consulted.
//   * NO `?token=` query-param fallback (accweb F7 finding: tokens leak
//     into URLs, referrers, proxy logs).
//   * Missing/empty/unknown cookie => 401 JSON `{"error":"unauthenticated"}`.
//   * Insufficient role => 403 JSON `{"error":"forbidden"}`.
//
// Wiring:
//   1. main.cpp constructs the auth dependencies (Connection, repo, manager,
//      auditor) and calls registerAuthFilters(app, deps) once. That registers
//      the three filters into Drogon's reflection registry so route
//      definitions can name them.
//   2. Handlers reference them in HttpConstraint vectors, e.g.:
//        app.registerHandler("/api/users", h, {drogon::Get, "RequireAdmin"});

#pragma once

#include "db/repositories/users_repo.hpp"

#include <drogon/HttpFilter.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace drogon {
class HttpAppFramework;
}

namespace acc::db {
class Connection;
}

namespace acc::auth {

class SessionManager;

// Name of the HttpOnly cookie used by this controller. Renamed from
// accweb's `accweb_session` to make collisions with a parallel accweb on
// the same domain harmless (security audit appendix).
inline constexpr std::string_view kSessionCookieName = "acc_controller_session";

// Keys the filter writes into HttpRequestPtr::attributes(). Handlers that
// need the authenticated user fetch them with these keys.
inline constexpr std::string_view kAttrUserId   = "acc.auth.user_id";
inline constexpr std::string_view kAttrRole     = "acc.auth.role";
inline constexpr std::string_view kAttrUsername = "acc.auth.username";

// SessionManager factory — the filter creates one per-request so the
// underlying Connection is fresh-per-request (avoiding sharing across
// event loops). main.cpp wires this with a lambda that opens its own
// per-handler-thread Connection.
using SessionManagerFactory = std::function<std::shared_ptr<SessionManager>()>;

// Connection factory — same rationale: filters need a Connection to look
// up users for role checks, and per-request connections are the safest
// concurrency model. SessionManager already takes a Connection in its
// ctor, so this is the *raw* Connection the handler can also reuse if it
// wants (we attach it to request attributes for handler reuse).
using ConnectionFactory =
    std::function<std::shared_ptr<acc::db::Connection>()>;

// Attribute key under which the filter stashes a fresh connection for
// the matched handler — saves the handler from opening its own and is
// the seam the integration tests rely on to share a sqlite handle.
inline constexpr std::string_view kAttrConnection = "acc.auth.conn";

// Configure the global factories that the filters will use. Must be
// called once at startup, before any request is served. Subsequent calls
// replace the factories (test-only behaviour).
void setAuthDependencies(SessionManagerFactory sessionMgrFactory,
                         ConnectionFactory     connFactory);

// Helper: read the authenticated user out of a request that's been through
// the filter chain. Returns std::nullopt if the filter wasn't applied
// (which is a programming error — handlers behind RequireAuth should
// never see nullopt). The variant returning a full User shape requires
// the filter to have looked it up; the lighter id/role/username version
// is what RequireAuth/RequireMod/RequireAdmin actually attach.
[[nodiscard]] std::optional<int64_t> userIdFromRequest(
    const drogon::HttpRequestPtr& req);
[[nodiscard]] std::optional<acc::db::Role> roleFromRequest(
    const drogon::HttpRequestPtr& req);
[[nodiscard]] std::optional<std::string> usernameFromRequest(
    const drogon::HttpRequestPtr& req);

// Reach back at the per-request Connection the filter opened. Returns
// nullptr if the request didn't go through any of these filters.
[[nodiscard]] std::shared_ptr<acc::db::Connection> connectionFromRequest(
    const drogon::HttpRequestPtr& req);

// Build a standard JSON error response (used by filters AND endpoints).
[[nodiscard]] drogon::HttpResponsePtr makeJsonError(
    drogon::HttpStatusCode code, std::string_view message);

// Filter: requires the request carry a valid session cookie. Any role
// accepted (viewer included). Attaches user info to request attributes.
class RequireAuth : public drogon::HttpFilter<RequireAuth, true /*auto*/> {
public:
    void doFilter(const drogon::HttpRequestPtr&        req,
                  drogon::FilterCallback&&             fcb,
                  drogon::FilterChainCallback&&        fccb) override;
};

// Filter: requires session AND role >= mod (i.e. admin OR mod). Viewers
// get 403. We bundle "auth" + "role" into one filter so handlers compose
// a single constraint string at the route registration site rather than
// chaining two filters (which Drogon supports but reads less obviously).
class RequireMod : public drogon::HttpFilter<RequireMod, true /*auto*/> {
public:
    void doFilter(const drogon::HttpRequestPtr&        req,
                  drogon::FilterCallback&&             fcb,
                  drogon::FilterChainCallback&&        fccb) override;
};

// Filter: requires session AND role == admin. 403 for mod and viewer.
class RequireAdmin : public drogon::HttpFilter<RequireAdmin, true /*auto*/> {
public:
    void doFilter(const drogon::HttpRequestPtr&        req,
                  drogon::FilterCallback&&             fcb,
                  drogon::FilterChainCallback&&        fccb) override;
};

}  // namespace acc::auth
