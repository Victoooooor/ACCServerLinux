// SPDX-License-Identifier: Apache-2.0
//
// REST endpoints for authentication + user management.
//
// Routes (matches the architecture.md "Auth + RBAC model" section):
//
//   POST   /api/login           public      session create + cookie set
//   POST   /api/logout          RequireAuth session revoke + cookie clear
//   GET    /api/me              RequireAuth current user info
//   GET    /api/users           RequireAdmin list all users
//   POST   /api/users           RequireAdmin create a user
//   DELETE /api/users/{id}      RequireAdmin delete user (not self)
//   POST   /api/users/{id}/password
//                              RequireAuth admin OR self password change
//   POST   /api/users/{id}/role RequireAdmin change role (not self-demote)
//
// All endpoints return JSON. All state-changing endpoints write an audit
// row before responding. Login flow is rate-limited per-IP via the
// LoginRateLimiter (5 fails / 5 min default per security audit F3).
//
// Cookie attributes (security audit F5, F7):
//   * HttpOnly      — javascript can't read the cookie
//   * Secure        — only sent over TLS (set behind a reverse proxy in prod)
//   * SameSite=Strict — no cross-origin send (CSRF defence)
//   * Path=/
//   * Max-Age = session TTL seconds
//   * No URL-token fallback EVER.

#pragma once

#include "auth/audit.hpp"
#include "auth/rate_limit.hpp"
#include "auth/session.hpp"

#include <chrono>
#include <functional>
#include <memory>

namespace drogon {
class HttpAppFramework;
}

namespace acc::db {
class Connection;
}

namespace acc::auth {

class SessionManager;

// Dependency bundle. Endpoints don't construct anything global; main.cpp
// builds the factories and hands them in. Connection factory must return
// a fresh per-request connection (sqlite3 is best used per-thread).
struct EndpointDeps {
    // Returns a fresh sqlite connection for the calling thread/request.
    std::function<std::shared_ptr<acc::db::Connection>()> connectionFactory;

    // Default session TTL when minting via /api/login. 24h matches the
    // architecture.md default; operators can dial this down via config.
    std::chrono::seconds sessionTtl{24 * 60 * 60};

    // If true, sets the `Secure` cookie attribute. Should be true in any
    // TLS-terminated deployment; tests / local dev pass false so the
    // cookie reaches a non-https client. NEVER false in production —
    // gated by a runtime check in main.cpp at boot.
    bool secureCookie{true};

    // Rate-limiter knobs. Defaults are the LoginRateLimiter::Config
    // defaults (5 fails / 5 min); exposed here so an operator can tighten
    // them via config without recompiling.
    LoginRateLimiter::Config rateLimit{};
};

// Wire all auth/user endpoints onto the supplied Drogon app instance.
// Also registers the auth filter dependencies (calls setAuthDependencies).
// Must be called once at startup before app.run().
void registerAuthRoutes(drogon::HttpAppFramework& app, EndpointDeps deps);

}  // namespace acc::auth
