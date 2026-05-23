// SPDX-License-Identifier: Apache-2.0
//
// Implementation of ControllerConfig::loadFromEnv.

#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace acc {

namespace {

// Tiny getenv wrapper returning std::string. Empty string when unset.
std::string env(const char* k)
{
    const char* v = std::getenv(k);
    return v ? std::string{v} : std::string{};
}

// Trim ASCII whitespace from both ends.
std::string trim(std::string s)
{
    auto first = std::find_if_not(s.begin(), s.end(),
        [](unsigned char c){ return std::isspace(c); });
    s.erase(s.begin(), first);
    auto last = std::find_if_not(s.rbegin(), s.rend(),
        [](unsigned char c){ return std::isspace(c); }).base();
    s.erase(last, s.end());
    return s;
}

std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
        [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
    return s;
}

// Split "host:port" into (host, port). Returns false on malformed input.
// IPv6 not handled — the controller listens on a single IPv4 address per
// the architecture (TLS terminates at a reverse proxy in production).
bool splitHostPort(std::string_view s, std::string& host, std::uint16_t& port)
{
    auto colon = s.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon == s.size() - 1) {
        return false;
    }
    host = std::string{s.substr(0, colon)};
    auto portStr = std::string{s.substr(colon + 1)};
    try {
        unsigned long parsed = std::stoul(portStr);
        if (parsed == 0 || parsed > 65535) return false;
        port = static_cast<std::uint16_t>(parsed);
    } catch (...) {
        return false;
    }
    return true;
}

// True iff host is a loopback literal we recognise. The dev-mode cookie
// downgrade is gated on this so a misconfigured prod box doesn't silently
// send Secure-less cookies over the public internet.
bool isLoopback(std::string_view host)
{
    return host == "127.0.0.1"
        || host == "::1"
        || host == "localhost";
}

bool parseInt(std::string_view s, int& out)
{
    try {
        size_t end = 0;
        const long v = std::stol(std::string{s}, &end);
        if (end != s.size()) return false;
        out = static_cast<int>(v);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseInt64(std::string_view s, int64_t& out)
{
    try {
        size_t end = 0;
        const long long v = std::stoll(std::string{s}, &end);
        if (end != s.size()) return false;
        out = static_cast<int64_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace

ControllerConfig loadConfigFromEnv()
{
    ControllerConfig c;

    // CONTROLLER_LISTEN
    if (auto raw = env("CONTROLLER_LISTEN"); !raw.empty()) {
        std::string host;
        std::uint16_t port = 0;
        if (splitHostPort(trim(raw), host, port)) {
            c.listenHost = std::move(host);
            c.listenPort = port;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_LISTEN malformed (\"" + raw +
                "\"); falling back to default 0.0.0.0:8080");
        }
    }

    if (auto v = env("CONTROLLER_PUBLIC_BASE_URL"); !v.empty()) {
        c.publicBaseUrl = trim(std::move(v));
    }

    if (auto v = env("CONTROLLER_DB_PATH"); !v.empty()) {
        c.dbPath = trim(std::move(v));
    }
    if (auto v = env("CONTROLLER_MIGRATIONS_DIR"); !v.empty()) {
        // Undocumented but accepted: lets dev mode point at the repo's
        // controller/migrations/ without rebuilding the image.
        c.migrationsDir = trim(std::move(v));
    }
    if (auto v = env("CONTROLLER_STATIC_ROOT"); !v.empty()) {
        c.staticRoot = trim(std::move(v));
    }

    if (auto v = env("CONTROLLER_ACC_BINARY_PATH"); !v.empty()) {
        c.accBinaryPath = trim(std::move(v));
    }
    if (auto v = env("CONTROLLER_ACC_CFG_ROOT"); !v.empty()) {
        c.accCfgRoot = trim(std::move(v));
    }

    if (auto v = env("CONTROLLER_FIRST_ADMIN_USERNAME"); !v.empty()) {
        c.firstAdminUsername = trim(std::move(v));
    }
    // NEVER a default — empty means "skip bootstrap".
    c.firstAdminPassword = env("CONTROLLER_FIRST_ADMIN_PASSWORD");

    // Docker socket: explicit override wins, then compose alias, then default.
    if (auto v = env("CONTROLLER_DOCKER_API_URL"); !v.empty()) {
        c.dockerApiUrl = trim(std::move(v));
    } else if (auto v2 = env("DOCKER_SOCKET_PROXY_URL"); !v2.empty()) {
        c.dockerApiUrl = trim(std::move(v2));
    }

    if (auto v = env("CONTROLLER_LOG_LEVEL"); !v.empty()) {
        c.logLevel = toLower(trim(std::move(v)));
    }

    if (auto v = env("CONTROLLER_IDLE_TIMEOUT_SECONDS"); !v.empty()) {
        int parsed = 0;
        if (parseInt(trim(v), parsed) && parsed >= 0 && parsed <= 86400 * 7) {
            c.idleTimeoutSeconds = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_IDLE_TIMEOUT_SECONDS invalid (\"" + v +
                "\"); using default " +
                std::to_string(c.idleTimeoutSeconds));
        }
    }

    if (auto v = env("CONTROLLER_HOST_NETIFACE"); !v.empty()) {
        c.hostNetInterface = trim(std::move(v));
    }

    if (auto v = env("CONTROLLER_INTERNAL_URL"); !v.empty()) {
        c.controllerInternalUrl = trim(std::move(v));
    }

    // ---- Instance resource limits ----
    if (auto v = env("CONTROLLER_INSTANCE_MEMORY_BYTES"); !v.empty()) {
        int64_t parsed = 0;
        if (parseInt64(trim(v), parsed) && parsed > 0) {
            c.instanceMemoryBytes = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_INSTANCE_MEMORY_BYTES invalid (\"" + v +
                "\"); using default " +
                std::to_string(c.instanceMemoryBytes));
        }
    }

    if (auto v = env("CONTROLLER_INSTANCE_NANO_CPUS"); !v.empty()) {
        int64_t parsed = 0;
        if (parseInt64(trim(v), parsed) && parsed > 0) {
            c.instanceNanoCpus = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_INSTANCE_NANO_CPUS invalid (\"" + v +
                "\"); using default " +
                std::to_string(c.instanceNanoCpus));
        }
    }

    if (auto v = env("CONTROLLER_INSTANCE_PIDS_LIMIT"); !v.empty()) {
        int64_t parsed = 0;
        if (parseInt64(trim(v), parsed) && parsed > 0) {
            c.instancePidsLimit = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_INSTANCE_PIDS_LIMIT invalid (\"" + v +
                "\"); using default " +
                std::to_string(c.instancePidsLimit));
        }
    }

    // Container log capping (M1 disk-exhaustion fix).
    if (auto v = env("CONTROLLER_LOG_MAX_SIZE"); !v.empty()) {
        c.containerLogMaxSize = trim(std::move(v));
    }
    if (auto v = env("CONTROLLER_LOG_MAX_FILES"); !v.empty()) {
        c.containerLogMaxFiles = trim(std::move(v));
    }

    // M5: instance read-only rootfs (gated, default false — see config.hpp).
    if (auto v = env("CONTROLLER_INSTANCE_READONLY_ROOTFS"); !v.empty()) {
        std::string lower = v;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char ch) {
                           return static_cast<char>(std::tolower(ch));
                       });
        c.instanceReadonlyRootfs =
            (lower == "1" || lower == "true" || lower == "yes" || lower == "on");
    }

    // ---- Instance cap ---------------------------------------------------
    if (auto v = env("CONTROLLER_MAX_INSTANCES"); !v.empty()) {
        int parsed = 0;
        if (parseInt(trim(v), parsed) && parsed >= 1 && parsed <= 1000) {
            c.maxInstances = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_MAX_INSTANCES invalid (\"" + v +
                "\"); using default " + std::to_string(c.maxInstances));
        }
    }

    // ---- Sidecar resource limits ----------------------------------------
    if (auto v = env("CONTROLLER_SIDECAR_MEMORY_BYTES"); !v.empty()) {
        int64_t parsed = 0;
        if (parseInt64(trim(v), parsed) && parsed >= 0) {
            c.sidecarMemoryBytes = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_SIDECAR_MEMORY_BYTES invalid (\"" + v +
                "\"); using default " + std::to_string(c.sidecarMemoryBytes));
        }
    }
    if (auto v = env("CONTROLLER_SIDECAR_NANO_CPUS"); !v.empty()) {
        int64_t parsed = 0;
        if (parseInt64(trim(v), parsed) && parsed >= 0) {
            c.sidecarNanoCpus = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_SIDECAR_NANO_CPUS invalid (\"" + v +
                "\"); using default " + std::to_string(c.sidecarNanoCpus));
        }
    }
    if (auto v = env("CONTROLLER_SIDECAR_PIDS_LIMIT"); !v.empty()) {
        int64_t parsed = 0;
        if (parseInt64(trim(v), parsed) && parsed >= 0) {
            c.sidecarPidsLimit = parsed;
        } else {
            c.warnings.emplace_back(
                "CONTROLLER_SIDECAR_PIDS_LIMIT invalid (\"" + v +
                "\"); using default " + std::to_string(c.sidecarPidsLimit));
        }
    }

    // ---- Wake-proxy + instance network (Task 9 / de-host-net) ---------
    if (auto v = env("CONTROLLER_WAKE_PROXY_IMAGE"); !v.empty()) {
        c.wakeProxyImage = trim(std::move(v));
    }
    if (auto v = env("CONTROLLER_INSTANCE_NETWORK"); !v.empty()) {
        c.instanceNetwork = trim(std::move(v));
    }

    // Lobby-keepalive: opt-in. Mirrors the parseBool style used above for the
    // read-only rootfs flag — accepts 1/true/yes/on (case-insensitive).
    if (auto v = env("CONTROLLER_LOBBY_KEEPALIVE_ENABLED"); !v.empty()) {
        std::string lower = v;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char ch) {
                           return static_cast<char>(std::tolower(ch));
                       });
        c.lobbyKeepaliveEnabled =
            (lower == "1" || lower == "true" || lower == "yes" || lower == "on");
    }
    if (auto v = env("CONTROLLER_NETHOLDER_IMAGE"); !v.empty()) {
        c.netholderImage = trim(std::move(v));
    }
    if (auto v = env("CONTROLLER_IPTABLES_INIT_IMAGE"); !v.empty()) {
        c.iptablesInitImage = trim(std::move(v));
    }
    if (auto v = env("CONTROLLER_MEMRECLAIM_ENABLED"); !v.empty()) {
        std::string lower = trim(std::move(v));
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char ch) {
                           return static_cast<char>(std::tolower(ch));
                       });
        c.memReclaimEnabled =
            (lower == "1" || lower == "true" || lower == "yes" || lower == "on");
    }
    if (auto v = env("CONTROLLER_MEMRECLAIM_IMAGE"); !v.empty()) {
        c.memReclaimImage = trim(std::move(v));
    }

    // Cookie hardening defaults:
    //   1. Explicit override via CONTROLLER_SECURE_COOKIE wins.
    //   2. CONTROLLER_PUBLIC_BASE_URL=http://... → Secure=false (HTTP only;
    //      browsers drop Secure cookies on plain HTTP regardless of host).
    //   3. Loopback bind → Secure=false (dev).
    //   4. Otherwise Secure=true (assume reverse proxy terminates TLS).
    if (auto overrideRaw = env("CONTROLLER_SECURE_COOKIE"); !overrideRaw.empty()) {
        std::string lower = overrideRaw;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char ch) {
                           return static_cast<char>(std::tolower(ch));
                       });
        c.secureCookie =
            !(lower == "0" || lower == "false" || lower == "no" || lower == "off");
    } else if (c.publicBaseUrl.rfind("http://", 0) == 0) {
        c.secureCookie = false;
    } else {
        c.secureCookie = !isLoopback(c.listenHost);
    }

    return c;
}

}  // namespace acc
