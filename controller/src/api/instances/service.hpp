// SPDX-License-Identifier: MIT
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

    // Name of the HOST network interface lazytainer sidecars should
    // listen on (via libpcap counter) to detect wake-on-traffic. Set
    // from CONTROLLER_HOST_NETIFACE env. Default `eth0` because that's
    // what most cloud VMs name their primary NIC; on bare-metal Arch /
    // modern systemd hosts it'll usually be `eno1` / `enp*` / etc.
    // (run `ip route get 8.8.8.8` on the host to see the default).
    std::string hostNetInterface{"eth0"};

    // Base URL the lazytainer sidecar uses to POST pause/wake callbacks
    // back into the controller. Sidecar runs on --network=host, so
    // 127.0.0.1:<controller-host-port> reaches the controller's
    // published port via host loopback. The /api/internal/* endpoints
    // gate by source IP == loopback; from external networks they 403.
    //
    // Empty => no callbacks emitted, sidecar falls back to hitting
    // Docker pause/unpause directly (faster, but the controller DB
    // will drift).
    std::string controllerInternalUrl{"http://127.0.0.1:8080"};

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
