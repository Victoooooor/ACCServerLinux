// SPDX-License-Identifier: Apache-2.0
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

    // DEAD under wake-proxy (was lazytainer's pcap NIC); unused.
    // Env: CONTROLLER_HOST_NETIFACE. Retained; removal is out of scope.
    std::string hostNetInterface{"eth0"};

    // Base URL the wake-proxy sidecar POSTs pause/wake callbacks to.
    // Set via CONTROLLER_INTERNAL_URL. The sidecar runs on the
    // acc-instances bridge and resolves the controller by Docker-DNS
    // name; `acc-controller` is the compose service name. The callback
    // is authenticated by a per-instance token (X-Lazytainer-Token header)
    // accepted from any peer that presents the matching value — the
    // bridge/DNS model replaces the old loopback+source-IP gate.
    //
    // Empty => no callbacks emitted (the sidecar will not attempt to
    // notify the controller; DB status will drift). This is NOT a
    // Docker-pause fallback — the wake-proxy has no Docker socket access.
    std::string controllerInternalUrl{"http://acc-controller:8080"};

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

    // CONTROLLER_LOBBY_KEEPALIVE_ENABLED — opt-in switch for the lobby-
    // session keepalive (netholder + iptables-init + wake-proxy MITM of
    // accServer's TCP to Kunos:909). When false (default), instance create
    // follows the classic bridged-instance path; when true, the controller
    // inserts a netholder pause container + a one-shot iptables-init that
    // installs the OUTPUT DNAT rule, and the game container is started with
    // NetworkMode=container:netholder-<uuid> so it inherits the rule
    // without holding NET_ADMIN. See acc-iptables-init/README.md and
    // udp-wake-proxy/kunos.go.
    //
    // Requires:
    //   * acc-iptables-init image built locally (or pulled into the daemon)
    //   * Docker on the host capable of `--cap-add NET_ADMIN`
    //   * KUNOS_RELAY_LISTEN set on the wake-proxy sidecar (already wired)
    bool lobbyKeepaliveEnabled{false};

    // CONTROLLER_NETHOLDER_IMAGE — image used for the per-instance pause
    // container under the keepalive flow. Just needs `sleep` from busybox or
    // similar; we default to Alpine.
    std::string netholderImage{"alpine:3.21"};

    // CONTROLLER_IPTABLES_INIT_IMAGE — image that joins the netholder's
    // netns with CAP_NET_ADMIN and installs one iptables OUTPUT DNAT rule
    // before exiting. Built from acc-iptables-init/.
    std::string iptablesInitImage{"acc-iptables-init:latest"};

    // ---- Memory-reclaim sidecar (opt-in) -------------------------------
    // CONTROLLER_MEMRECLAIM_ENABLED — when true, every successful pause()
    // is followed by a short-lived privileged sidecar spawn that writes
    // to the target container's cgroup-v2 memory.reclaim file. Frees
    // paused-instance RSS immediately instead of waiting for organic
    // memory pressure. Default OFF (paused containers stay resident; the
    // kernel's LRU + pressure path handles eviction correctly at low
    // scale). See acc-memreclaim/README.md for the threat model.
    //
    // Requires:
    //   * acc-memreclaim image built locally
    //   * Host on cgroup-v2 (default on Docker 29 with systemd cgroup
    //     driver — verified at runtime by inspecting the bind path; the
    //     sidecar exits non-zero if the file doesn't exist)
    //   * Swap configured on the host (`swapon --show`) — without swap,
    //     reclaim still drops file-backed pages but anon pages have
    //     nowhere to go and may OOM the paused container
    bool memReclaimEnabled{false};

    // CONTROLLER_MEMRECLAIM_IMAGE — image to spawn for the reclaim
    // operation. Built from acc-memreclaim/. Pin by digest in production.
    std::string memReclaimImage{"acc-memreclaim:latest"};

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
