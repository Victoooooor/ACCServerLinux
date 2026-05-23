// SPDX-License-Identifier: Apache-2.0
//
// Auditor — thin convenience wrapper over `audit_repo`.
//
// What this layer adds beyond a raw insertAudit() call:
//   * Auto-stamps `ts` from an injected clock (testable expiry behaviour).
//   * Convenience methods for the most-common audit kinds so callers don't
//     repeat string literals like "login.success" / "instance.start" in
//     every handler. Centralised vocabulary => greppable action strings.
//   * Never throws: audit failures must NOT block the operation being
//     audited (you don't want a transient sqlite lock to abort a login).
//     Insert errors are swallowed and logged at WARN level instead. This
//     is deliberate; the trade-off is "best-effort forensics" vs "noisy
//     user-facing 500s for a non-functional concern".
//
// Action-string convention (lowercase dotted, noun.verb):
//   login.success, login.failed, logout
//   user.create,  user.delete,  user.update_password, user.update_role
//   instance.create, instance.start, instance.stop, instance.pause,
//   instance.unpause, instance.delete
//   session.revoke_all
//
// Resource strings, when present, follow "type:id" — e.g. "user:42",
// "instance:abc-123". Matches the architecture.md example.

#pragma once

#include "auth/session.hpp"  // ClockFn / realtimeClock

#include <json/value.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace acc::db {
class Connection;
}

namespace acc::auth {

class Auditor {
public:
    Auditor(acc::db::Connection& conn, ClockFn clock = realtimeClock());

    // Generic write path. All convenience methods below funnel through this.
    // Never throws — DB failures are logged at WARN and dropped (see above).
    void log(std::optional<int64_t>     userId,
             std::string                action,
             std::optional<std::string> resource,
             std::optional<std::string> ip,
             Json::Value                details = {}) noexcept;

    // ---------------------------------------------------------------------
    // Convenience helpers — the common action kinds get named methods so
    // callers don't have to memorise the action-string vocabulary.
    // ---------------------------------------------------------------------

    void loginSuccess(int64_t userId, std::optional<std::string> ip) noexcept;

    // Logs the username the attacker tried (so an operator can spot
    // dictionary attacks). userId is always nullopt here — we don't even
    // know whether such a user exists, and revealing that via the audit
    // log would be a (mild) information leak via correlation.
    void loginFailed(std::string_view             usernameTried,
                     std::optional<std::string>   ip,
                     std::optional<std::string>   reason = std::nullopt) noexcept;

    void logout(int64_t userId, std::optional<std::string> ip) noexcept;

    // For instance lifecycle / state changes. `action` is the verb without
    // the "instance." prefix (e.g. "start", "pause"). Resource string is
    // composed as "instance:<id>" automatically.
    void instanceAction(int64_t                    userId,
                        std::string_view           instanceId,
                        std::string_view           action,
                        std::optional<std::string> ip) noexcept;

    // User-management audit. `targetUserId` is the user being acted upon
    // (may be the same as `actorUserId` for self-service password change).
    void userAction(int64_t                    actorUserId,
                    int64_t                    targetUserId,
                    std::string_view           action,
                    std::optional<std::string> ip,
                    Json::Value                details = {}) noexcept;

private:
    acc::db::Connection& conn_;
    ClockFn              clock_;
};

}  // namespace acc::auth
