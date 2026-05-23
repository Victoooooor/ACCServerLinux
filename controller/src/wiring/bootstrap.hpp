// SPDX-License-Identifier: Apache-2.0
//
// Startup glue between ControllerConfig and the various subsystem deps
// structs. Kept here (not in main.cpp) so it can be unit-tested without
// dragging in drogon::app(), and so main.cpp stays a thin coordinator.
//
// Nothing here owns long-lived state — the functions return small POD
// structs (or void after side-effects) that main.cpp stores on the stack.

#pragma once

#include "config.hpp"

#include <trantor/utils/Logger.h>

#include <filesystem>
#include <string>

namespace acc::db {
class Connection;
}

namespace acc::wiring {

// Map a CONTROLLER_LOG_LEVEL string onto a trantor log level. Unrecognised
// values fall back to kInfo and the function returns false so the caller
// can log a warning.
bool parseLogLevel(const std::string& s, trantor::Logger::LogLevel& out);

// If the users table is empty and `cfg.firstAdminPassword` is non-empty,
// insert an admin user with the configured username and a freshly bcrypt-
// hashed password. Returns true if the admin was created, false otherwise.
//
// Throws on DB error (we WANT the controller to fail fast if bootstrap
// breaks — partial-init is worse than no init). The empty-password skip
// path is silent here; the caller logs the WARN so the message includes
// the *username* the operator should remember to seed manually.
bool seedFirstAdminIfNeeded(acc::db::Connection& conn,
                            const ControllerConfig& cfg);

// Make sure the parent directory of the SQLite file exists. Creates with
// 0700 (owner-only) — the DB holds bcrypt hashes and session tokens, both
// of which are worth tightening filesystem perms on.
//
// Throws std::filesystem::filesystem_error if creation fails.
void ensureDbParentDir(const std::filesystem::path& dbPath);

}  // namespace acc::wiring
