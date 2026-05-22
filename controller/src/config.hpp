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

    // ---- Instance resource limits ---------------------------------------
    // These are applied to every ACC instance container on creation.
    // Defaults provide a safe ceiling that prevents a single runaway Wine
    // process from starving the host. Operators can raise them via env.
    //
    // CONTROLLER_INSTANCE_MEMORY_BYTES — default 2 GiB (2147483648).
    // Passed as HostConfig.Memory.
    int64_t instanceMemoryBytes{2LL * 1024 * 1024 * 1024};  // 2 GiB

    // CONTROLLER_INSTANCE_NANO_CPUS — default 2.0 CPUs (2_000_000_000 ns).
    // Passed as HostConfig.NanoCpus (hard CFS quota).
    int64_t instanceNanoCpus{2'000'000'000LL};

    // CONTROLLER_INSTANCE_PIDS_LIMIT — default 512.
    // Passed as HostConfig.PidsLimit.
    int64_t instancePidsLimit{512};

    // ---- Container log capping (M1 disk-exhaustion fix) ----------------
    // Controls the json-file logging driver limits emitted in HostConfig.
    // LogConfig for every spawned container (ACC instance + lazytainer
    // sidecar).  These bound container stdout/stderr log growth on the
    // host and are the programmatic half of the M1 fix; the other half
    // is putting $ACC_CFG_HOST_PATH on a quota'd filesystem (the bind
    // mount is RW and accServer writes logs/results there unbounded).
    //
    // CONTROLLER_LOG_MAX_SIZE  — json-file max-size option, e.g. "10m".
    //   Accepts any value Docker's json-file driver accepts.
    // CONTROLLER_LOG_MAX_FILES — json-file max-file option (string so
    //   the daemon receives the exact value it expects, e.g. "3").
    std::string containerLogMaxSize{"10m"};  // CONTROLLER_LOG_MAX_SIZE
    std::string containerLogMaxFiles{"3"};   // CONTROLLER_LOG_MAX_FILES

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

    // ---- Wake-proxy + instance network (Task 9 / de-host-net) ---------
    // CONTROLLER_WAKE_PROXY_IMAGE — image ref for the per-instance
    // wake-proxy sidecar (replaces acc-lazytainer:latest). Default
    // "acc-wake-proxy:latest" matches the udp-wake-proxy Dockerfile output.
    // Override to use a pinned digest or a private registry image.
    std::string wakeProxyImage{"acc-wake-proxy:latest"};

    // CONTROLLER_INSTANCE_NETWORK — Docker bridge network name that ACC
    // instance containers and their wake-proxy sidecars join. Instances are
    // no longer host-net; they connect to this bridge so the proxy can reach
    // them by Docker-DNS name (acc-instance-<id>). The network must exist
    // before instances are created (compose.yml declares it; the operator
    // can also create it with `docker network create <name>`).
    // Default "acc-instances".
    std::string instanceNetwork{"acc-instances"};

    // ---- Cookie hardening ----------------------------------------------
    // If true, auth/endpoints sets the `Secure` attribute on the session
    // cookie. We default to false ONLY when the listener is bound to
    // loopback (dev convenience); production / non-loopback always true.
    // Computed by loadFromEnv() so callers don't have to redo the check.
    bool secureCookie{true};

    // M5 hardening — gated flag for ACC instance read-only rootfs.
    //
    // When true, ACC instance containers are started with ReadonlyRootfs=true
    // and explicit tmpfs mounts for paths Wine must write at runtime (/tmp,
    // /root/.wine, /opt/server/log). Defaults to false because Wine's runtime
    // behaviour under a read-only rootfs has NOT been validated in our Wine
    // image — enabling without testing risks the ACC server failing silently.
    //
    // To enable: set CONTROLLER_INSTANCE_READONLY_ROOTFS=true in the compose
    // env and smoke-test all instance lifecycle stages (create → start → log
    // → stop → remove) before shipping. Sidecar read-only is always-on (it is
    // stateless and has been confirmed stable).
    bool instanceReadonlyRootfs{false};

    // Warnings encountered during parsing — non-fatal, accumulated so
    // main.cpp can log them once after the logger is fully configured.
    std::vector<std::string> warnings;
};

// Read ControllerConfig from the process environment. Never throws; on a
// malformed value the field falls back to its default and a warning is
// pushed onto cfg.warnings.
ControllerConfig loadConfigFromEnv();

}  // namespace acc
