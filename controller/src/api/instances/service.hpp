// SPDX-License-Identifier: Apache-2.0
//
// InstanceService — orchestration layer for instance CRUD.
//
// Responsibility split (handlers vs service):
//   * Handlers do HTTP-shape work: parse body, extract path/cookie params,
//     decide status code, render Json::Value response. They do not know
//     about Docker, SQLite, or filesystem.
//   * Service does the lifecycle work: allocates ports, writes config to
//     disk, talks to Docker via the IDockerClient seam, talks to the
//     sidecar manager via ISidecarManager, writes the SQLite row, and
//     enforces the status-transition state machine.
//
// State machine (see implementation for the full table). The cardinal
// rule: refuse a transition that's already complete (idempotent endpoints
// are explicitly handled at the handler layer, not here), and refuse a
// transition that doesn't make physical sense (e.g. pause on a stopped
// container — there's nothing to pause).
//
// Error model:
//   * InstanceNotFound        — 404 at the API
//   * InstanceConflictError    — 409 (name taken, status mismatch)
//   * InstancePortExhaustion  — 503
//   * Any other std::exception — 500, message logged
//
// Why interfaces (IDockerClient, ISidecarManager) instead of injecting
// the concrete classes directly:
//   * acc::docker::Client and acc::lazytainer::SidecarManager don't have
//     virtual methods (intentional — they're concrete RAII wrappers, not
//     polymorphic objects). To unit-test InstanceService without a live
//     Docker daemon we need a swappable seam. Adding `virtual` to the
//     existing classes would be invasive (and bump every TU); a thin
//     interface that the production adapter implements is local to this
//     module and zero-cost in production (one virtual call per docker
//     verb, dwarfed by the network hop).
//   * The interfaces live in this header rather than a separate one
//     because the service is their only consumer; promoting them out of
//     api/instances/ would tempt other modules to depend on the abstraction
//     instead of the concrete client, which would lose the type-checked
//     coupling that catches Docker-API drift.

#pragma once

#include "api/instances/dto.hpp"

#include "docker/types.hpp"
#include "instance/config.hpp"
#include "lazytainer/config.hpp"

#include <drogon/utils/coroutine.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace acc::docker {
class Client;
}
namespace acc::lazytainer {
class SidecarManager;
}
namespace acc::db {
class Connection;
}

namespace acc::api::instances {

// ---------------------------------------------------------------------------
// Domain-level exceptions. Handlers translate to HTTP status codes.
// ---------------------------------------------------------------------------

class InstanceNotFound : public std::runtime_error {
public:
    explicit InstanceNotFound(const std::string& id)
        : std::runtime_error("instance not found: " + id) {}
};

class InstanceConflictError : public std::runtime_error {
public:
    explicit InstanceConflictError(const std::string& msg)
        : std::runtime_error(msg) {}
};

class InstancePortExhaustion : public std::runtime_error {
public:
    InstancePortExhaustion()
        : std::runtime_error("no free port pair available") {}
};

// ---------------------------------------------------------------------------
// IDockerClient — virtual seam over the methods the service actually uses.
// Production: DockerClientAdapter wraps acc::docker::Client.
// Tests:      FakeDockerClient (in tests/api/instances/) records calls
//             and synthesises responses.
// ---------------------------------------------------------------------------

class IDockerClient {
public:
    virtual ~IDockerClient() = default;

    virtual drogon::Task<acc::docker::ContainerInspectResult> createContainer(
        const acc::docker::ContainerCreateSpec& spec) = 0;

    virtual drogon::Task<void> startContainer(std::string_view id) = 0;
    virtual drogon::Task<void> stopContainer(
        std::string_view id, std::chrono::seconds grace) = 0;
    virtual drogon::Task<void> pauseContainer(std::string_view id) = 0;
    virtual drogon::Task<void> unpauseContainer(std::string_view id) = 0;
    virtual drogon::Task<void> removeContainer(
        std::string_view id, bool force) = 0;

    virtual drogon::Task<acc::docker::ContainerInspectResult> inspectContainer(
        std::string_view id) = 0;
};

// ---------------------------------------------------------------------------
// ISidecarManager — same idea for the lazytainer sidecar lifecycle.
// ---------------------------------------------------------------------------

class ISidecarManager {
public:
    virtual ~ISidecarManager() = default;

    virtual drogon::Task<std::string> spawn(
        const acc::lazytainer::SidecarConfig& cfg) = 0;
    virtual drogon::Task<void> destroy(std::string_view sidecarId) = 0;
    virtual drogon::Task<std::string> recreate(
        std::string_view oldSidecarId,
        const acc::lazytainer::SidecarConfig& newCfg) = 0;
};

// ---------------------------------------------------------------------------
// Production adapters — defined in service.cpp.
// ---------------------------------------------------------------------------

std::unique_ptr<IDockerClient> makeDockerClientAdapter(
    acc::docker::Client& real);

std::unique_ptr<ISidecarManager> makeSidecarManagerAdapter(
    acc::lazytainer::SidecarManager& real);

// ---------------------------------------------------------------------------
// Service dependencies — wired by main.cpp (or test harness), passed by
// reference to handlers. We keep the struct small and copyable so a route
// closure can capture it by value without dragging around a shared_ptr web.
// ---------------------------------------------------------------------------

struct ServiceDeps {
    // Factory returning a fresh per-request sqlite connection. Matches the
    // auth-subsystem convention (auth/endpoints.cpp).
    std::function<std::shared_ptr<acc::db::Connection>()> connectionFactory;

    // Docker + sidecar interfaces. Service borrows by reference — the
    // caller (main.cpp / test harness) owns the lifetime.
    IDockerClient*       docker  {nullptr};
    ISidecarManager*     sidecar {nullptr};

    // Filesystem root for per-instance config dirs. Each instance lives at
    // `configRoot / <uuid>`. Defaults to /var/lib/controller/instances.
    std::filesystem::path configRoot{"/var/lib/controller/instances"};

    // Image ref for ACC instance containers. Architecture.md uses
    // `acc-server-wine`; tests pass any placeholder.
    std::string accImage{"acc-server-wine:latest"};

    // Read-only host path for the ACC binary tree, mounted into every
    // instance at /opt/server/binary. Empty -> mount omitted (test only).
    std::filesystem::path accBinaryHostPath;

    // Hard cap on the number of ACC instances that may exist concurrently.
    // create() rejects with InstanceConflictError when the current DB row
    // count >= maxInstances. Bounds worst-case host load:
    //   maxInstances * per-instance-resource-limits.
    // Default 10; override via CONTROLLER_MAX_INSTANCES env.
    int maxInstances{10};

    // Configuration knob: maximum number of port slots. Allocator walks
    // 0..maxPortSlots-1 looking for a free pair. 100 == architecture cap.
    int maxPortSlots{100};

    // Base port for allocation. Architecture default 9231.
    int basePort{9231};

    // DEAD under wake-proxy (was lazytainer's pcap NIC); unused.
    std::string hostNetInterface{"eth0"};

    // Base URL the wake-proxy sidecar POSTs pause/wake callbacks to.
    // The sidecar is bridged (acc-instances network) and resolves the
    // controller by Docker-DNS name. Callbacks are authenticated by a
    // per-instance token (X-Lazytainer-Token) accepted from any peer
    // that presents the matching value — the bridge/DNS model replaces
    // the old loopback + source-IP gate.
    //
    // Empty => no callbacks emitted (DB status drifts). This is NOT a
    // Docker-pause fallback — the wake-proxy has no Docker socket access.
    std::string controllerInternalUrl{"http://acc-controller:8080"};

    // ---- Instance resource limits (H1) ---------------------------------
    // Applied to the ACC instance container on create. Defaults mirror
    // the ControllerConfig defaults (2 GiB / 2 CPUs / 512 pids) and are
    // overridden by the matching CONTROLLER_INSTANCE_* env vars via
    // main.cpp. Tests can leave these at default or set them explicitly
    // to verify that buildAccContainerSpec wires them into the spec.
    int64_t instanceMemoryBytes{2LL * 1024 * 1024 * 1024};  // 2 GiB
    int64_t instanceNanoCpus{2'000'000'000LL};               // 2 CPUs
    int64_t instancePidsLimit{512};

    // Container log capping (M1 disk-exhaustion fix).
    // Emitted as HostConfig.LogConfig on every spawned ACC instance
    // container. json-file driver with these limits bounds the container
    // stdout/stderr on the host filesystem. Defaults match the
    // ControllerConfig defaults; main.cpp overwrites from config.
    std::string containerLogMaxSize{"10m"};   // maps to CONTROLLER_LOG_MAX_SIZE
    std::string containerLogMaxFiles{"3"};    // maps to CONTROLLER_LOG_MAX_FILES

    // Clock function (epoch-second now). Defaults to system clock; tests
    // pin to a known value for deterministic created_at / updated_at.
    std::function<std::int64_t()> now;

    // M5 hardening: when true, ACC instance containers are started with
    // ReadonlyRootfs + tmpfs for Wine-writable paths. Defaults to false until
    // validated in the Wine image. See config.hpp for the full rationale.
    bool instanceReadonlyRootfs{false};

    // Docker bridge network name for ACC instance containers.
    // Instances are connected to this network instead of running with
    // --network=host. The wake-proxy sidecar joins the same network and
    // forwards traffic to the instance by Docker-DNS name. Matches
    // CONTROLLER_INSTANCE_NETWORK env var (default "acc-instances").
    std::string instanceNetwork{"acc-instances"};

    // ---- Lobby-session keepalive support -------------------------------
    // To intercept accServer's outbound TCP to Kunos (and route it through
    // the wake-proxy sidecar) we need an iptables OUTPUT DNAT rule inside
    // the instance's network namespace. To keep cap_drop ALL on the game
    // container we use a Kubernetes-style pause container ("netholder") to
    // own the netns, plus a short-lived init container that joins the
    // netns with CAP_NET_ADMIN and installs the rule. See
    // udp-wake-proxy/kunos.go and acc-iptables-init/.
    //
    // netholderImage: pause container, just runs `sleep infinity`. Defaults
    //                 to a small Alpine. cap_drop ALL.
    // iptablesInitImage: one-shot installer; see acc-iptables-init/.
    std::string netholderImage{"alpine:3.21"};
    std::string iptablesInitImage{"acc-iptables-init:latest"};

    // Master switch for the entire lobby-keepalive pipeline. When false
    // (default), create() behaves exactly as before: the game container is
    // attached directly to the instance bridge with no netholder, no init,
    // no Kunos relay redirection. When true, create() inserts the netholder
    // pause container + iptables-init in the lifecycle and the game
    // container's NetworkMode flips to `container:netholder-<uuid>`. The
    // wake-proxy still spawns either way — the relay listener it includes
    // is harmless when no DNAT rule points at it.
    bool lobbyKeepaliveEnabled{false};

    // ---- Memory-reclaim sidecar (opt-in) -------------------------------
    // When `memReclaimEnabled` is true, pause() spawns a short-lived
    // privileged sidecar (acc-memreclaim) right after `docker pause`
    // succeeds. The sidecar writes a byte count to the target container's
    // cgroup-v2 `memory.reclaim` file, evicting anon pages to swap and
    // dropping clean file-backed pages immediately rather than waiting
    // for organic memory pressure.
    //
    // Default OFF — only useful when the operator has many paused
    // instances on a memory-tight host. At low scale the kernel's LRU +
    // pressure path handles eviction correctly without any sidecar.
    //
    // Hardening posture documented in acc-memreclaim/README.md +
    // docs/audit-security-selfhosted.md (Round-3 entry).
    bool memReclaimEnabled{false};
    std::string memReclaimImage{"acc-memreclaim:latest"};

    // ---- Log-tailing lifecycle hooks -----------------------------------
    // Wired by main.cpp to LogTailer so the controller starts streaming a
    // container's `docker logs` into the per-instance event bus the moment
    // the instance starts running, and stops when it is stopped/removed.
    // architecture.md:171 ("on instance start -> tail logs"). Both optional:
    // null => no-op, which is what the unit tests rely on.
    //
    // onInstanceStarted(instanceId, containerId): begin tailing. Fired after
    //   start() has flipped the row to "running" (a pause/unpause does NOT
    //   re-fire — the log follow-stream survives a docker pause).
    // onInstanceStopped(instanceId): cancel the tail + drop the bus. Fired by
    //   stop() and remove(); the stopped container's log stream has ended, so
    //   leaving the tailer running would just spin in its reconnect backoff.
    std::function<void(const std::string& instanceId,
                       const std::string& containerId)> onInstanceStarted;
    std::function<void(const std::string& instanceId)>  onInstanceStopped;
};

// ---------------------------------------------------------------------------
// InstanceService — single-class orchestration of the lifecycle.
// ---------------------------------------------------------------------------

class InstanceService {
public:
    explicit InstanceService(ServiceDeps deps);

    // Non-copyable, non-movable: deps may carry interior references in
    // future revisions and the service is a long-lived singleton anyway.
    InstanceService(const InstanceService&)            = delete;
    InstanceService& operator=(const InstanceService&) = delete;

    // create() — allocate port, write config, create Docker container
    // (NOT started yet), spawn sidecar, insert DB row. Returns the populated
    // detail DTO on success.
    //
    // Rollback contract: if ANY step after port allocation fails, the
    // service undoes the work it has completed (best-effort, exceptions
    // from rollback are swallowed and logged). After a failed create()
    // the system is in the same state it was before — no stray DB rows,
    // no stray Docker containers, no orphaned port reservations.
    drogon::Task<InstanceDetail> create(
        const CreateInstanceRequest& req,
        std::optional<std::int64_t>  ownerUserId);

    // Mutators. Each enforces the status-transition guard before issuing
    // the Docker call. On guard failure throws InstanceConflictError; on
    // missing instance throws InstanceNotFound.
    drogon::Task<void> start (std::string_view id);
    drogon::Task<void> pause (std::string_view id);
    drogon::Task<void> wake  (std::string_view id);   // = unpause
    drogon::Task<void> stop  (std::string_view id);

    // remove() ensures the container is stopped, removes container +
    // sidecar, deletes the DB row + on-disk config directory. Idempotent:
    // returns silently if `id` is not found (handler maps to 204).
    drogon::Task<bool> remove(std::string_view id);

    // Read paths — synchronous (DB-only, no Docker hop).
    [[nodiscard]] std::vector<InstanceSummary> list();
    [[nodiscard]] std::optional<InstanceDetail> get(std::string_view id);
    [[nodiscard]] std::optional<acc::instance::InstanceConfig> getConfig(
        std::string_view id);

    // Private helper for pause(): spawn acc-memreclaim against the
    // freshly-paused container's cgroup-v2 memory.reclaim file. Public on
    // the class so tests can invoke it directly without round-tripping
    // through pause(). Fire-and-tolerant — failures logged + swallowed.
    drogon::Task<void> reclaimPausedInstance(
        std::string instanceId, std::string targetContainerId);

    // Lookup the per-instance internal callback token. Used by the
    // /api/internal/* handler to validate the X-Lazytainer-Token header.
    //
    // Return semantics:
    //   * std::nullopt              -> no row with that id (caller: 404)
    //   * row with NULL  token col  -> returns optional<string>("")
    //                                  (caller: legacy row — fall back
    //                                  to the loopback-source check)
    //   * row with token set        -> returns optional<string>(<token>)
    //                                  (caller: header must match exact)
    [[nodiscard]] std::optional<std::string> getInternalToken(
        std::string_view id);

    // Config-write path. Permitted only when status is "stopped" or
    // "paused" — starting/running instances refuse the write with a 409
    // because accServer doesn't re-read config without a restart.
    drogon::Task<void> updateConfig(
        std::string_view id,
        const acc::instance::InstanceConfig& cfg);

private:
    ServiceDeps deps_;
};

// ---------------------------------------------------------------------------
// Free helpers exposed for tests (and reused by handlers).
// ---------------------------------------------------------------------------

// Build the ContainerCreateSpec for a fresh ACC instance container. Kept
// out of the InstanceService class so tests can assert the spec shape
// without a full service ctor.
//
// `readonlyRootfs` gates M5 hardening: when true, ReadonlyRootfs=true is set
// on HostConfig and explicit tmpfs entries are added for paths Wine must write
// at runtime. Defaults to false; only enable after runtime validation.
//
// `instanceNetwork`: Docker bridge network name (default "acc-instances").
// The instance connects to this bridge rather than running host-net; the
// wake-proxy sidecar joins the same network and reaches the instance by
// Docker-DNS name. No host portBindings on the instance (proxy publishes).
// `instanceNetwork` accepts either a Docker network name (e.g. "acc-instances")
// or a `container:<name>` reference. The latter is what the netholder model
// uses: the game container joins the netholder's already-set-up netns,
// inheriting its iptables rules without holding NET_ADMIN itself.
[[nodiscard]] acc::docker::ContainerCreateSpec buildAccContainerSpec(
    std::string_view              instanceId,
    std::string_view              accImage,
    std::uint16_t                 udpPort,
    std::uint16_t                 tcpPort,
    const std::filesystem::path&  configDir,
    const std::filesystem::path&  accBinaryHostPath,
    std::int64_t                  memoryBytes     = 2LL * 1024 * 1024 * 1024,
    std::int64_t                  nanoCpus        = 2'000'000'000LL,
    std::int64_t                  pidsLimit       = 512,
    std::string_view              logMaxSize      = "10m",
    std::string_view              logMaxFiles     = "3",
    bool                          readonlyRootfs  = false,
    std::string_view              instanceNetwork = "acc-instances");

// Build the spec for the netholder pause container. It owns the network
// namespace shared by the iptables-init container and the actual instance
// container, so iptables rules installed at startup persist for the lifetime
// of the netholder. Just runs `sleep infinity` — minimal attack surface,
// cap_drop ALL, ~16MB memory cap. Naming convention: `netholder-<uuid>`.
[[nodiscard]] acc::docker::ContainerCreateSpec buildNetholderSpec(
    std::string_view instanceId,
    std::string_view image,
    std::string_view instanceNetwork = "acc-instances");

// Build the spec for the one-shot iptables-init container. Joins the
// netholder's netns via `--network=container:netholder-<uuid>`, requires
// CAP_NET_ADMIN to write the OUTPUT DNAT rule, exits as soon as the rule is
// installed. autoRemove=true so the controller doesn't need to clean it up.
//
// Env (forwarded to acc-iptables-init/setup.sh):
//   WAKE_PROXY_HOST  Docker DNS name of the wake-proxy on the bridge
//                    (typically "wake-proxy-<uuid>").
//   KUNOS_IP / KUNOS_PORT / WAKE_PROXY_PORT  optional overrides.
[[nodiscard]] acc::docker::ContainerCreateSpec buildIptablesInitSpec(
    std::string_view instanceId,
    std::string_view image,
    std::string_view wakeProxyHost,
    std::string_view kunosIp   = "131.153.158.178",
    std::uint16_t    kunosPort = 909,
    std::uint16_t    relayPort = 9090);

// Build the spec for the one-shot acc-memreclaim container. Triggered by
// the controller's pause() right after `docker pause` succeeds, writes the
// byte count to the target container's cgroup-v2 `memory.reclaim`, exits.
// See acc-memreclaim/README.md for the threat-model walkthrough.
//
// Hardening (Tier-A from the 2026-05-23 audit):
//   * scratch image + static binary (~3 MB)
//   * cap_drop ALL, cap_add DAC_OVERRIDE only (narrow cap; bypasses DAC
//     on the bind-mounted file — no syscall power)
//   * network=none (no listener, no client, no DNS)
//   * read-only rootfs + tmpfs /tmp (8 MiB)
//   * single-file bind mount: ONE container's memory.reclaim path
//     (NOT /sys/fs/cgroup wholesale)
//   * pids=8, mem=16M, cpu=0.1
//   * autoRemove, no-new-privileges, lifetime ~10 ms typical
//
// Cgroup path is computed from the FULL container id (Docker's systemd-
// cgroup driver names scopes `docker-<full-id>.scope`). Caller must pass
// the full id, not the truncated short id Docker prints in `ps`.
[[nodiscard]] acc::docker::ContainerCreateSpec buildMemReclaimSpec(
    std::string_view instanceId,
    std::string_view targetContainerId,
    std::string_view image,
    std::uint64_t    bytes = 0);    // 0 == "max int64" sentinel

// Generate a fresh 128-bit UUID (version 4) as a lowercase hex string with
// dashes (8-4-4-4-12). Uses OpenSSL RAND_bytes for entropy.
[[nodiscard]] std::string generateInstanceUuid();

// Generate a 256-bit (32-byte) random token rendered as 64 lowercase hex
// chars. Used as the per-instance bearer the lazytainer sidecar must
// present on `X-Lazytainer-Token` when it POSTs the /api/internal/*
// pause/wake callback. 256 bits is overkill against a per-instance brute
// force, but it costs nothing and removes "should this be longer?" from
// the threat model.
[[nodiscard]] std::string generateCallbackToken();

// Validate that a name is acceptable: 1..64 chars, [A-Za-z0-9._-].
// Matches the auth/endpoints.cpp username policy. Public for tests.
[[nodiscard]] bool isValidInstanceName(std::string_view name);

// Validate that a string is a canonical RFC 4122 v4 UUID (36 chars,
// lowercase hex + four dashes). Used at the perimeter of every
// wake-proxy URL construction so a future code path that ever surfaced a
// non-UUID `instanceId` cannot turn into an SSRF on the acc-instances
// bridge (security review N3, 2026-05-23). Public for tests.
[[nodiscard]] bool isValidInstanceIdForUrl(std::string_view id);

// Merge "leave password unchanged" sentinel values from an incoming PUT
// body into the existing on-disk SettingsConfig. The contract is:
//   * incoming.<pw> empty  -> overwrite with existing.<pw>
//   * incoming.<pw> non-empty -> keep incoming.<pw>
// Applied to password, adminPassword, spectatorPassword. The empty-string
// sentinel is the wire-protocol counterpart of the response-side scrubber
// in dto.cpp::stripPasswordsFromResponse — see that comment for why the
// empty string is the sentinel of choice.
//
// Public for tests; the service uses it inside updateConfig().
void mergePasswordsFromExisting(
    acc::instance::SettingsConfig&       incoming,
    const acc::instance::SettingsConfig& existing);

}  // namespace acc::api::instances
