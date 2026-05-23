// SPDX-License-Identifier: Apache-2.0
//
// REST handler for /api/audit.
//
// One endpoint, admin-only:
//   GET /api/audit?action=&user=&resource=&limit=&offset=
//     -> 200 { entries: [...], total: N }
//     -> 401 unauthenticated
//     -> 403 forbidden (non-admin)
//
// Wiring contract (mirrors api/instances/handlers.hpp):
//   * main.cpp constructs the Dependencies bundle and calls
//     registerAuditRoutes() at startup.
//   * The Connection itself is *not* part of Dependencies — the handler
//     reaches one out of the request via
//     acc::auth::connectionFromRequest(req), the same way the instances
//     handler does. The auth filter chain attaches a per-request
//     Connection so audit-reads see a consistent snapshot.
//
// We deliberately do NOT audit-log the audit reads themselves. Doing so
// would fill the table with self-referential noise on every admin
// page-refresh OR require an "exclude audit.list" filter on every query.
// Architecture.md §"Audit log" treats read access as a passive operation.

#pragma once

namespace drogon {
class HttpAppFramework;
}

namespace acc::api::audit {

// Dependency bundle. Reserved for future use — the repository layer is
// presently a set of free functions (acc::db::findAudit / countAudit /
// findUserById), so the handler captures no state today. We keep the
// bundle struct so the registration signature is forward-compatible: when
// repos become classes (or pick up a query cache), the corresponding
// pointer slides into this struct without breaking main.cpp's call site.
//
// All fields default to nullptr; the handler tolerates an empty bundle.
struct Dependencies {
    // Reserved. The handler currently dispatches to acc::db::findAudit
    // and acc::db::countAudit directly. Wire main.cpp to pass nullptr.
    void* auditRepo{nullptr};

    // Reserved. The handler currently uses acc::db::findUserById.
    void* usersRepo{nullptr};

    // Reserved. Audit-reads are not themselves audited (see header comment)
    // so the Auditor isn't invoked. Wire main.cpp to pass nullptr.
    void* auditor{nullptr};
};

// Register GET /api/audit. Must be called once at startup, after the auth
// filters are registered so "acc::auth::RequireAdmin" resolves.
void registerAuditRoutes(drogon::HttpAppFramework& app,
                         Dependencies              deps);

}  // namespace acc::api::audit
