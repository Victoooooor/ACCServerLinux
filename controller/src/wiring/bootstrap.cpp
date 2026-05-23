// SPDX-License-Identifier: Apache-2.0

#include "wiring/bootstrap.hpp"

#include "auth/password.hpp"
#include "db/connection.hpp"
#include "db/repositories/users_repo.hpp"

#include <trantor/utils/Logger.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

namespace fs = std::filesystem;

namespace acc::wiring {

bool parseLogLevel(const std::string& s, trantor::Logger::LogLevel& out)
{
    std::string lower = s;
    std::transform(lower.begin(), lower.end(), lower.begin(),
        [](unsigned char c){ return static_cast<char>(std::tolower(c)); });

    if (lower == "trace") { out = trantor::Logger::kTrace; return true; }
    if (lower == "debug") { out = trantor::Logger::kDebug; return true; }
    if (lower == "info")  { out = trantor::Logger::kInfo;  return true; }
    if (lower == "warn" || lower == "warning") {
        out = trantor::Logger::kWarn;  return true;
    }
    if (lower == "error") { out = trantor::Logger::kError; return true; }
    // Unknown — default to info, return false so caller warns.
    out = trantor::Logger::kInfo;
    return false;
}

void ensureDbParentDir(const fs::path& dbPath)
{
    auto parent = dbPath.parent_path();
    if (parent.empty()) return;
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
        throw fs::filesystem_error(
            "failed to create DB parent dir", parent, ec);
    }
    // Tighten permissions to owner-only. Not fatal if the chmod fails
    // (e.g. on a tmpfs that ignores perm bits — the test harness).
    std::error_code ignore;
    fs::permissions(parent,
        fs::perms::owner_all,
        fs::perm_options::replace,
        ignore);
}

bool seedFirstAdminIfNeeded(acc::db::Connection& conn,
                            const ControllerConfig& cfg)
{
    // Cheap "is table empty?" probe via prepare + step. No COUNT(*) to
    // avoid scanning a large users table on every restart in some future
    // scenario (today the table is small either way; idiomatic exit-early).
    auto stmt = conn.prepare("SELECT 1 FROM users LIMIT 1");
    if (stmt.step()) {
        // Already have at least one user — bootstrap is a no-op.
        return false;
    }

    if (cfg.firstAdminPassword.empty()) {
        LOG_WARN << "no users in DB and CONTROLLER_FIRST_ADMIN_PASSWORD is "
                    "empty — skipping first-admin bootstrap. Set the env "
                    "var and restart, OR seed an admin via a separate "
                    "CLI step. Until then, every authenticated endpoint "
                    "will 401.";
        return false;
    }

    // We DO NOT enforce the auth-subsystem's "min 12 chars" policy here
    // because bootstrap is an operator action by definition: if the
    // operator wants to seed a weak placeholder and force-change-on-login,
    // that's their call. The bcrypt hashPassword call still enforces the
    // minimum cost (10) so the hash itself is strong.
    const auto hash = acc::auth::hashPassword(cfg.firstAdminPassword);

    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    acc::db::User u;
    u.username     = cfg.firstAdminUsername;
    u.passwordHash = hash;
    u.role         = acc::db::Role::Admin;
    u.createdAt    = now;
    const int64_t rowid = acc::db::insertUser(conn, u);

    LOG_WARN << "first-admin bootstrap: created admin user '"
             << cfg.firstAdminUsername << "' (id=" << rowid
             << "). Change the password immediately via "
                "POST /api/users/" << rowid << "/password.";
    return true;
}

}  // namespace acc::wiring
