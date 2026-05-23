// SPDX-License-Identifier: Apache-2.0
//
// REST handlers for /api/instances.
//
// Wiring contract (mirrors auth/endpoints.hpp):
//   * One Dependencies bundle is constructed by main.cpp and passed to
//     registerInstanceRoutes() at startup. The bundle owns the InstanceService
//     and the Auditor factory.
//   * The handlers themselves are free functions declared here for
//     greppability — registerInstanceRoutes() wraps each in a small lambda
//     that captures the shared HandlerCtx.
//
// Authentication is enforced upstream by the RequireAuth / RequireMod /
// RequireAdmin filters from acc::auth — handlers can assume the user
// context attributes (user_id, role, username) are populated.
//
// RBAC per architecture.md:
//   POST   /api/instances              admin or mod
//   GET    /api/instances              any authenticated user (viewer+)
//   GET    /api/instances/{id}         viewer+
//   POST   /api/instances/{id}/start   admin or mod
//   POST   /api/instances/{id}/pause   admin or mod
//   POST   /api/instances/{id}/wake    admin or mod
//   POST   /api/instances/{id}/stop    admin or mod
//   DELETE /api/instances/{id}         admin only
//   GET    /api/instances/{id}/config  viewer+
//   PUT    /api/instances/{id}/config  admin or mod (status must be stopped/paused)

#pragma once

#include "api/instances/service.hpp"

#include <functional>
#include <memory>
#include <string_view>

namespace drogon {
class HttpAppFramework;
}

namespace acc::api::instances {

// Dependency bundle handed to registerInstanceRoutes.
struct Dependencies {
    // The service instance. Owned by the caller; must outlive the routes.
    InstanceService* service{nullptr};
};

// Register every /api/instances/... route on the supplied app instance.
// Must be called once at startup, after the auth subsystem has registered
// its filters (so the filter name strings are resolvable).
void registerInstanceRoutes(drogon::HttpAppFramework& app,
                            Dependencies              deps);

// ---- Exposed for unit testing only -----------------------------------------

namespace detail {

// Returns true iff `ip` is a strict loopback address (127.x.x.x in decimal,
// ::1, or the IPv4-mapped form ::ffff:127.x.x.x). Used by the internal
// pause/wake callback to gate legacy NULL-token rows; RFC1918 ranges are
// intentionally NOT accepted (M2 security fix).
bool isStrictLoopback(std::string_view ip);

}  // namespace detail

}  // namespace acc::api::instances
