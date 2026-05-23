// SPDX-License-Identifier: Apache-2.0

#include "auth/audit.hpp"

#include "db/connection.hpp"
#include "db/repositories/audit_repo.hpp"

#include <trantor/utils/Logger.h>

#include <string>
#include <utility>

namespace acc::auth {

namespace {

// Compose "instance:<id>" / "user:<id>" without sprintf indirection.
std::string makeResourceString(std::string_view type, std::string_view id)
{
    std::string out;
    out.reserve(type.size() + 1 + id.size());
    out.append(type);
    out.push_back(':');
    out.append(id);
    return out;
}

std::string makeUserResource(int64_t id)
{
    return std::string{"user:"} + std::to_string(id);
}

}  // namespace

Auditor::Auditor(acc::db::Connection& conn, ClockFn clock)
    : conn_{conn}, clock_{std::move(clock)}
{
}

void Auditor::log(std::optional<int64_t>     userId,
                  std::string                action,
                  std::optional<std::string> resource,
                  std::optional<std::string> ip,
                  Json::Value                details) noexcept
{
    try {
        acc::db::AuditEntry e{};
        e.userId   = userId;
        e.action   = std::move(action);
        e.resource = std::move(resource);
        e.ip       = std::move(ip);
        e.ts       = clock_();
        e.details  = std::move(details);
        (void)acc::db::insertAudit(conn_, e);
    } catch (const std::exception& ex) {
        // Best-effort: a DB hiccup here mustn't propagate to the caller.
        // Log via Trantor (Drogon's logger) at WARN level so operators
        // see the failure but the user-visible op still succeeds.
        LOG_WARN << "Auditor: insert failed (" << ex.what()
                 << ") — audit row dropped";
    } catch (...) {
        LOG_WARN << "Auditor: insert failed (unknown exception) "
                    "— audit row dropped";
    }
}

void Auditor::loginSuccess(int64_t userId, std::optional<std::string> ip) noexcept
{
    log(userId, "login.success", std::nullopt, std::move(ip));
}

void Auditor::loginFailed(std::string_view             usernameTried,
                          std::optional<std::string>   ip,
                          std::optional<std::string>   reason) noexcept
{
    Json::Value details;
    details["username_tried"] = std::string{usernameTried};
    if (reason.has_value()) {
        details["reason"] = *reason;
    }
    log(std::nullopt, "login.failed", std::nullopt, std::move(ip),
        std::move(details));
}

void Auditor::logout(int64_t userId, std::optional<std::string> ip) noexcept
{
    log(userId, "logout", std::nullopt, std::move(ip));
}

void Auditor::instanceAction(int64_t                    userId,
                             std::string_view           instanceId,
                             std::string_view           action,
                             std::optional<std::string> ip) noexcept
{
    std::string fullAction{"instance."};
    fullAction.append(action);
    log(userId, std::move(fullAction),
        makeResourceString("instance", instanceId), std::move(ip));
}

void Auditor::userAction(int64_t                    actorUserId,
                         int64_t                    targetUserId,
                         std::string_view           action,
                         std::optional<std::string> ip,
                         Json::Value                details) noexcept
{
    std::string fullAction{"user."};
    fullAction.append(action);
    log(actorUserId, std::move(fullAction),
        makeUserResource(targetUserId), std::move(ip), std::move(details));
}

}  // namespace acc::auth
