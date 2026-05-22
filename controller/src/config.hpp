// SPDX-License-Identifier: MIT
//
// Process-wide runtime configuration for the controller, parsed from
// environment variables at startup.
//
// One pure struct + a single `loadFromEnv()` free function: keeps env
// parsing testable (we can hand a fake getenv into a future overload) and
// avoids strewing `std::getenv()` calls through main.cpp.
//
// All defaults match docker/compose.yml so that running the binary outside
// compose (e.g. in a `cmake --build && ./controller` dev loop) Just Works
// as long as the data directory exists.
//
// Security note (audit-security.md §1):
//   * The bootstrap admin password has NO default. If unset, we skip the
//     first-admin seed and log a loud WARN so the operator notices.
//   * The auth subsystem refuses to send `Secure` cookies over plaintext
//     HTTP when bound to non-loopback addresses; see `requireSecureCookie`
//     for the gating logic.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace acc {

struct ControllerConfig {
    // ---- HTTP listener --------------------------------------------------
    // Parsed from CONTROLLER_LISTEN ("HOST:PORT"). Defaults to 0.0.0.0:8080.
    std::string   listenHost{"0.0.0.0"};
    std::uint16_t listenPort{8080};

    // CONTROLLER_PUBLIC_BASE_URL — empty in dev. Used only for log lines
    // today; later for CSRF origin checks and email link building.
    std::string publicBaseUrl;

    // ---- Persistence ----------------------------------------------------
    // CONTROLLER_DB_PATH. Migrator runs on startup against this file.
    std::filesystem::path dbPath{"/var/lib/controller/data/controller.db"};

    // Where the SQL migration files live INSIDE the container. The Dockerfile
    // copies controller/migrations -> here at image build time.
    std::filesystem::path migrationsDir{"/usr/local/share/controller/migrations"};

    // SPA static bundle root.
    std::filesystem::path staticRoot{"/var/lib/controller/static"};

    // ---- ACC asset paths ------------------------------------------------
    std::filesystem::path accBinaryPath{"/srv/acc/binary"};
    std::filesystem::path accCfgRoot{"/srv/acc/cfg"};

    // ---- First-admin bootstrap -----------------------------------------
    std::string firstAdminUsername{"admin"};
    // Empty => skip bootstrap with a WARN. NEVER defaults to a real password.
    std::string firstAdminPassword;

    // ---- Docker socket proxy -------------------------------------------
    // CONTROLLER_DOCKER_API_URL takes precedence; DOCKER_SOCKET_PROXY_URL
    // is honoured as a fallback for compatibility with the compose env var.
    std::string dockerApiUrl{"http://docker-socket-proxy:2375"};

    // ---- Logging --------------------------------------------------------
    // One of trace|debug|info|warn|error (case-insensitive).
    std::string logLevel{"info"};

    // ---- Idle / auto-pause ---------------------------------------------
    // Default lazytainer inactiveTimeout for newly-spawned instances.
    int idleTimeoutSeconds{1800};

    // Name of the HOST network interface the lazytainer sidecar listens
    // on. From CONTROLLER_HOST_NETIFACE. Default `eth0` (typical cloud
    // VM); set explicitly on bare-metal hosts where the primary NIC is
    // `eno1` / `enp*` / etc. Determine on the host via:
    //   ip route get 8.8.8.8 | awk '/dev/ {print $5; exit}'
    std::string hostNetInterface{"eth0"};

    // Base URL the lazytainer sidecar POSTs back into for the
    // loopback pause/wake callback. Set via CONTROLLER_INTERNAL_URL.
    // Default `http://127.0.0.1:8080` works whenever the controller
    // is published on host port 8080 (compose's
    // ${CONTROLLER_HTTP_PORT:-8080}:8080). Override only if you've
    // remapped the host port or run multiple controllers behind a
    // shared reverse proxy.
    std::string controllerInternalUrl{"http://127.0.0.1:8080"};

    // ---- Instance cap --------------------------------------------------
    // CONTROLLER_MAX_INSTANCES — maximum number of ACC instances that may
    // exist simultaneously. create() rejects with 409 once this limit is
    // reached. Default 10 keeps aggregate host load bounded even without
    // per-instance resource limits.
    int maxInstances{10};

    // ---- Sidecar resource limits ----------------------------------------
    // Applied to each lazytainer sidecar container so a misbehaving sidecar
    // (or a compromise of one) cannot exhaust host resources.

    // CONTROLLER_SIDECAR_MEMORY_BYTES — HostConfig.Memory for the sidecar.
    // Default 64 MiB (67108864). 0 means "daemon default" (unlimited).
    int64_t sidecarMemoryBytes{64LL * 1024 * 1024};

    // CONTROLLER_SIDECAR_NANO_CPUS — HostConfig.NanoCpus for the sidecar.
    // Default 0.1 CPU expressed in nanoseconds (100_000_000).
    // 0 means "daemon default" (unlimited).
    int64_t sidecarNanoCpus{100'000'000LL};

    // CONTROLLER_SIDECAR_PIDS_LIMIT — HostConfig.PidsLimit for the sidecar.
    // Default 64. 0 means "daemon default" (unlimited).
    int64_t sidecarPidsLimit{64LL};

    // ---- Cookie hardening ----------------------------------------------
    // If true, auth/endpoints sets the `Secure` attribute on the session
    // cookie. We default to false ONLY when the listener is bound to
    // loopback (dev convenience); production / non-loopback always true.
    // Computed by loadFromEnv() so callers don't have to redo the check.
    bool secureCookie{true};

    // Warnings encountered during parsing — non-fatal, accumulated so
    // main.cpp can log them once after the logger is fully configured.
    std::vector<std::string> warnings;
};

// Read ControllerConfig from the process environment. Never throws; on a
// malformed value the field falls back to its default and a warning is
// pushed onto cfg.warnings.
ControllerConfig loadConfigFromEnv();

}  // namespace acc
