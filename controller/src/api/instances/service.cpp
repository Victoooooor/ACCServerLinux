// SPDX-License-Identifier: Apache-2.0
//
// Implementation of InstanceService. See service.hpp for the contract.

#include "api/instances/service.hpp"

#include "db/connection.hpp"
#include "db/repositories/instances_repo.hpp"
#include "db/repositories/users_repo.hpp"
#include "docker/client.hpp"
#include "docker/errors.hpp"
#include "docker/types.hpp"
#include "instance/config_io.hpp"
#include "lazytainer/config.hpp"
#include "lazytainer/sidecar.hpp"

#include <drogon/HttpAppFramework.h>   // drogon::app() — sleepCoro target loop
#include <drogon/utils/coroutine.h>
#include <openssl/rand.h>
#include <trantor/utils/Logger.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace fs = std::filesystem;

namespace acc::api::instances {

// =========================================================================
// Production adapters over the concrete Client / SidecarManager.
//
// They look pointless (one-line forwarders) but they exist for the same
// reason every adapter does: they isolate the concrete dependency from
// the consumer so tests can swap in a fake without recompiling the world.
// =========================================================================

namespace {

class DockerClientAdapter final : public IDockerClient {
public:
    explicit DockerClientAdapter(acc::docker::Client& real) : real_{real} {}

    drogon::Task<acc::docker::ContainerInspectResult> createContainer(
        const acc::docker::ContainerCreateSpec& spec) override
    {
        co_return co_await real_.createContainer(spec);
    }
    drogon::Task<void> startContainer(std::string_view id) override
    {
        co_await real_.startContainer(id);
    }
    drogon::Task<void> stopContainer(std::string_view id,
                                     std::chrono::seconds grace) override
    {
        co_await real_.stopContainer(id, grace);
    }
    drogon::Task<void> pauseContainer(std::string_view id) override
    {
        co_await real_.pauseContainer(id);
    }
    drogon::Task<void> unpauseContainer(std::string_view id) override
    {
        co_await real_.unpauseContainer(id);
    }
    drogon::Task<void> removeContainer(std::string_view id, bool force) override
    {
        co_await real_.removeContainer(id, force);
    }
    drogon::Task<acc::docker::ContainerInspectResult> inspectContainer(
        std::string_view id) override
    {
        co_return co_await real_.inspectContainer(id);
    }

private:
    acc::docker::Client& real_;
};

class SidecarManagerAdapter final : public ISidecarManager {
public:
    explicit SidecarManagerAdapter(acc::lazytainer::SidecarManager& real)
        : real_{real} {}

    drogon::Task<std::string> spawn(
        const acc::lazytainer::SidecarConfig& cfg) override
    {
        co_return co_await real_.spawn(cfg);
    }
    drogon::Task<void> destroy(std::string_view sidecarId) override
    {
        co_await real_.destroy(sidecarId);
    }
    drogon::Task<std::string> recreate(
        std::string_view oldSidecarId,
        const acc::lazytainer::SidecarConfig& newCfg) override
    {
        co_return co_await real_.recreate(oldSidecarId, newCfg);
    }

private:
    acc::lazytainer::SidecarManager& real_;
};

}  // namespace

std::unique_ptr<IDockerClient> makeDockerClientAdapter(
    acc::docker::Client& real)
{
    return std::make_unique<DockerClientAdapter>(real);
}

std::unique_ptr<ISidecarManager> makeSidecarManagerAdapter(
    acc::lazytainer::SidecarManager& real)
{
    return std::make_unique<SidecarManagerAdapter>(real);
}

// =========================================================================
// Free helpers
// =========================================================================

std::string generateInstanceUuid()
{
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error(
            "acc::api::instances::generateInstanceUuid: RAND_bytes failed");
    }
    // RFC 4122 §4.4: version 4 (random) variant 1 (10xx).
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);

    static constexpr char kHex[] = "0123456789abcdef";
    auto hex2 = [&](std::size_t off, std::size_t n, std::string& out) {
        for (std::size_t i = 0; i < n; ++i) {
            out.push_back(kHex[(bytes[off + i] >> 4) & 0x0F]);
            out.push_back(kHex[bytes[off + i] & 0x0F]);
        }
    };
    std::string out;
    out.reserve(36);
    hex2(0, 4, out);  out.push_back('-');
    hex2(4, 2, out);  out.push_back('-');
    hex2(6, 2, out);  out.push_back('-');
    hex2(8, 2, out);  out.push_back('-');
    hex2(10, 6, out);
    return out;
}

std::string generateCallbackToken()
{
    std::array<unsigned char, 32> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error(
            "acc::api::instances::generateCallbackToken: RAND_bytes failed");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (auto b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

bool isValidInstanceName(std::string_view name)
{
    if (name.empty() || name.size() > 64) return false;
    for (char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

void mergePasswordsFromExisting(
    acc::instance::SettingsConfig&       incoming,
    const acc::instance::SettingsConfig& existing)
{
    // Empty string in the wire payload = "leave the current value alone".
    // See dto.hpp::stripPasswordsFromResponse for the rationale; this is
    // the symmetric write-side handling.
    if (incoming.password.empty()) {
        incoming.password = existing.password;
    }
    if (incoming.adminPassword.empty()) {
        incoming.adminPassword = existing.adminPassword;
    }
    if (incoming.spectatorPassword.empty()) {
        incoming.spectatorPassword = existing.spectatorPassword;
    }
}

acc::docker::ContainerCreateSpec buildAccContainerSpec(
    std::string_view      instanceId,
    std::string_view      accImage,
    std::uint16_t         udpPort,
    std::uint16_t         tcpPort,
    const fs::path&       configDir,
    const fs::path&       accBinaryHostPath,
    std::int64_t          memoryBytes,
    std::int64_t          nanoCpus,
    std::int64_t          pidsLimit,
    std::string_view      logMaxSize,
    std::string_view      logMaxFiles,
    bool                  readonlyRootfs,
    std::string_view      instanceNetwork)
{
    acc::docker::ContainerCreateSpec spec;
    spec.image = std::string{accImage};
    // Container name lets `docker ps` and the SPA's UI both find the
    // instance without going through the DB. Deterministic.
    spec.name = std::string{"acc-instance-"} + std::string{instanceId};

    // Discovery label for `docker ps --filter label=acc.controller.instance_id=<id>`.
    // (gotcha #10 in CLAUDE.md). The lazytainer.group label is no longer needed:
    // the wake-proxy sidecar locates the instance by Docker-DNS name
    // (acc-instance-<id>) on the shared bridge, not by label scanning.
    spec.labels = {
        {"acc.controller.instance_id", std::string{instanceId}},
    };

    // Task 7 — bridged networking (de-host-net / C1 security fix).
    // The instance joins the acc-instances bridge instead of running with
    // --network=host. Host-publish (portBindings) belongs to the wake-proxy
    // sidecar (Task 8); the instance is unexposed on the host.
    // ExposedPorts lets `docker ps` surface the right values to operators.
    spec.networkMode = std::string{instanceNetwork};
    // Docker rejects `ExposedPorts` when NetworkMode shares another container's
    // netns (`container:<name>`) — the netns owner (netholder) declares the
    // ports if anyone needs them. In the classic bridged case we still set
    // exposedPorts so `docker ps` surfaces the right values to operators.
    const bool sharedNetns =
        instanceNetwork.substr(0, std::string_view{"container:"}.size())
            == "container:";
    if (!sharedNetns) {
        spec.exposedPorts = {
            {udpPort, "udp"},
            {tcpPort, "tcp"},
        };
    }
    // Instance has NO host portBindings — the proxy publishes instead.

    // Mount the per-instance config dir RW into the standard accServer
    // path. Wine prefix and binary volume are mounted by the controller
    // image at deploy time (architecture.md "Volume layout"); we only
    // wire what's per-instance.
    spec.mounts.push_back(acc::docker::VolumeMount{
        /*source=*/configDir.string(),
        /*target=*/"/opt/server/cfg",
        /*type=*/"bind",
        /*readOnly=*/false,
    });
    if (!accBinaryHostPath.empty()) {
        spec.mounts.push_back(acc::docker::VolumeMount{
            /*source=*/accBinaryHostPath.string(),
            /*target=*/"/opt/server/binary",
            /*type=*/"bind",
            /*readOnly=*/true,
        });
    }

    spec.restartPolicy =
        acc::docker::RestartPolicy{"unless-stopped", /*maximumRetryCount=*/0};

    // Hardening. accServer.exe under Wine doesn't need NET_ADMIN; drop ALL
    // and re-add nothing. no-new-privileges blocks setuid escalation paths.
    spec.capDrop    = {"ALL"};
    spec.securityOpt = {"no-new-privileges:true"};

    // Resource limits (H1 — audit-security-selfhosted.md).
    // Cap memory, hard CPU, and process-table size so a single runaway
    // Wine process cannot starve the host or fork-bomb the kernel.
    if (memoryBytes > 0) spec.memoryBytes = memoryBytes;
    if (nanoCpus    > 0) spec.nanoCpus    = nanoCpus;
    if (pidsLimit   > 0) spec.pidsLimit   = pidsLimit;

    // Disk-exhaustion guard (M1): cap container stdout/stderr log files.
    // The per-instance cfg dir is RW-mounted and accServer writes logs /
    // results there too — put $ACC_CFG_HOST_PATH on a quota'd filesystem
    // as a complementary safeguard (see docs/audit-security-selfhosted.md).
    if (!logMaxSize.empty() || !logMaxFiles.empty()) {
        acc::docker::ContainerLogConfig lc;
        lc.driver = "json-file";
        if (!logMaxSize.empty())  lc.opts.emplace_back("max-size",  std::string{logMaxSize});
        if (!logMaxFiles.empty()) lc.opts.emplace_back("max-file",  std::string{logMaxFiles});
        spec.logConfig = std::move(lc);
    }

    // M5 hardening — gated by readonlyRootfs (default false).
    //
    // Wine needs to write to several locations at runtime:
    //   /tmp            — scratch for Wine + the Go runtime
    //   /root/.wine     — Wine prefix (registry, fake Windows FS)
    //   /opt/server/log — accServer.exe writes logs here
    //
    // The config dir (/opt/server/cfg) is already a bind mount (above)
    // so it is writable regardless of the rootfs flag.
    //
    // IMPORTANT: this MUST be validated at runtime before enabling in
    // production. Wine's behaviour under a read-only rootfs depends on
    // the exact image layering; some distributions write to paths we
    // haven't enumerated here. Enable via CONTROLLER_INSTANCE_READONLY_ROOTFS=true
    // and smoke-test the full lifecycle (create → start → logs → stop →
    // remove) before shipping.
    if (readonlyRootfs) {
        spec.readonlyRootfs = true;
        spec.tmpfs = {
            {"/tmp",            "size=256m,mode=1777"},
            {"/root/.wine",     "size=512m,mode=0700"},
            {"/opt/server/log", "size=64m,mode=0755"},
        };
    }

    // Suppress the image's HEALTHCHECK for controller-spawned instances.
    // The acc-server-wine image ships a 30s TCP-probe HEALTHCHECK (added
    // as the L4 audit fix). Docker 29 on cgroup-v2 hosts implicitly
    // unfreezes the freezer cgroup to run that probe's `docker exec`,
    // which DEFEATS `docker pause`: paused instances bounce
    // paused→running every healthcheck interval, none of those wakes go
    // through the controller API (so the DB and the wake-proxy keepalive
    // get out of sync). The controller has its own state authority +
    // wake-proxy idle reporting, so Docker's healthcheck is redundant
    // here. Standalone use of the image (outside the controller) keeps
    // the HEALTHCHECK because the spec override only affects
    // controller-created containers.
    spec.disableHealthcheck = true;

    return spec;
}

// -----------------------------------------------------------------------------
// Lobby-keepalive lifecycle: netholder + iptables-init container specs.
// -----------------------------------------------------------------------------
//
// Rationale and lifecycle are documented in acc-iptables-init/README.md.
// One paragraph here: the game container must run with cap_drop ALL, but the
// outbound TCP redirect to the wake-proxy requires CAP_NET_ADMIN to install
// an iptables rule. We satisfy both by parking the netns in a separate pause
// container (the netholder), running a short-lived init container with
// NET_ADMIN that joins the netns and installs the rule, then starting the
// game container with `--network=container:netholder-<uuid>` so it inherits
// the netns and the rule without holding the cap.

acc::docker::ContainerCreateSpec buildNetholderSpec(
    std::string_view instanceId,
    std::string_view image,
    std::string_view instanceNetwork)
{
    acc::docker::ContainerCreateSpec spec;
    spec.name        = std::string{"netholder-"} + std::string{instanceId};
    spec.image       = std::string{image};
    spec.cmd         = {"sleep", "infinity"};
    spec.networkMode = std::string{instanceNetwork};

    // Tightest possible posture for a do-nothing process. The netholder owns
    // the netns but otherwise has zero job; no caps, read-only rootfs, nobody
    // user, miniscule resource cap.
    spec.user           = std::string{"65534:65534"};
    spec.capDrop        = {"ALL"};
    spec.securityOpt    = {"no-new-privileges:true"};
    spec.readonlyRootfs = true;
    spec.memoryBytes    = 16LL * 1024 * 1024;   // 16 MiB
    spec.nanoCpus       = 50'000'000LL;          // 0.05 CPU
    spec.pidsLimit      = 16;

    // Survive controller / daemon restarts — without the netholder, the
    // shared netns and its iptables rule disappear and the instance loses
    // its lobby keepalive on next start.
    acc::docker::RestartPolicy rp;
    rp.name              = "unless-stopped";
    rp.maximumRetryCount = 0;
    spec.restartPolicy   = rp;

    spec.labels = {
        {"acc.controller.instance_id", std::string{instanceId}},
        {"acc.controller.role",        "netholder"},
    };

    // Cap log growth — sleep produces nothing, but the policy is the same
    // everywhere on the platform.
    acc::docker::ContainerLogConfig lc;
    lc.driver = "json-file";
    lc.opts   = {{"max-size", "1m"}, {"max-file", "1"}};
    spec.logConfig = lc;

    return spec;
}

acc::docker::ContainerCreateSpec buildIptablesInitSpec(
    std::string_view instanceId,
    std::string_view image,
    std::string_view wakeProxyHost,
    std::string_view kunosIp,
    std::uint16_t    kunosPort,
    std::uint16_t    relayPort)
{
    acc::docker::ContainerCreateSpec spec;
    spec.name  = std::string{"iptables-init-"} + std::string{instanceId};
    spec.image = std::string{image};

    // Join the netholder's netns. The init container does not get its own
    // bridge endpoint; it operates entirely in the namespace owned by the
    // netholder.
    spec.networkMode = std::string{"container:netholder-"}
                     + std::string{instanceId};

    // The single elevated container in the architecture. setup.sh is short,
    // auditable, and exits within milliseconds — the privileged process
    // lifetime is bounded by DNS resolve + one `iptables -A` call.
    spec.capDrop      = {"ALL"};
    spec.capAdd       = {"NET_ADMIN"};
    spec.securityOpt  = {"no-new-privileges:true"};

    spec.env = {
        std::string{"WAKE_PROXY_HOST="}  + std::string{wakeProxyHost},
        std::string{"KUNOS_IP="}         + std::string{kunosIp},
        std::string{"KUNOS_PORT="}       + std::to_string(kunosPort),
        std::string{"WAKE_PROXY_PORT="}  + std::to_string(relayPort),
    };

    // Auto-cleanup: the init runs once and exits; we don't want a stopped
    // shell hanging around in `docker ps -a`.
    spec.autoRemove = true;

    spec.labels = {
        {"acc.controller.instance_id", std::string{instanceId}},
        {"acc.controller.role",        "iptables-init"},
    };
    return spec;
}

acc::docker::ContainerCreateSpec buildMemReclaimSpec(
    std::string_view instanceId,
    std::string_view targetContainerId,
    std::string_view image,
    std::uint64_t    bytes)
{
    acc::docker::ContainerCreateSpec spec;
    spec.name  = std::string{"memreclaim-"} + std::string{instanceId};
    spec.image = std::string{image};

    // Single-file bind: ONE container's memory.reclaim, NOT the whole
    // /sys/fs/cgroup tree. Docker's systemd-cgroup driver names scopes
    // `docker-<full-id>.scope` under /sys/fs/cgroup/system.slice — the
    // caller must pass the FULL container id (Docker's truncated 12-char
    // short id would not resolve).
    const std::string srcPath =
        std::string{"/sys/fs/cgroup/system.slice/docker-"}
        + std::string{targetContainerId} + ".scope/memory.reclaim";
    acc::docker::VolumeMount m;
    m.source   = srcPath;
    m.target   = "/r";
    m.type     = "bind";
    m.readOnly = false;
    spec.mounts.push_back(m);

    // ---- Hardening posture (see acc-memreclaim/README.md threat model) ----
    // No network reach. The binary doesn't dial anything; even DNS would
    // be an attack surface, so we eliminate it.
    spec.networkMode = std::string{"none"};
    // DAC_OVERRIDE is the single cap we need: cgroup files are owned by
    // root with mode 0200/0644 depending on kernel; even root inside a
    // container can't write without DAC_OVERRIDE under cap_drop ALL.
    // No SYS_ADMIN, no SYS_RESOURCE — those would be kitchen-sink caps
    // and unnecessary; the kernel respects DAC for memory.reclaim and
    // doesn't add cap checks beyond it.
    spec.capDrop      = {"ALL"};
    spec.capAdd       = {"DAC_OVERRIDE"};
    spec.securityOpt  = {"no-new-privileges:true"};
    // Lock the rootfs read-only; the binary writes ONLY to /r (the bind).
    spec.readonlyRootfs = true;
    spec.tmpfs          = {{"/tmp", "size=8m,mode=1777"}};
    // Resource floor that's still plenty for one syscall + one write,
    // ceiling that prevents fork-bomb or memory abuse if the binary is
    // ever compromised.
    spec.memoryBytes = 16LL * 1024 * 1024;
    spec.nanoCpus    = 100'000'000LL;   // 0.1 CPU
    spec.pidsLimit   = 8;
    spec.autoRemove  = true;

    spec.env = {
        // 0 sentinel -> max int64 in the binary. Kernel clamps to actual
        // RSS + returns EAGAIN once it can't reclaim more, which the
        // binary treats as success.
        bytes == 0
            ? std::string{"BYTES=9223372036854775807"}
            : std::string{"BYTES="} + std::to_string(bytes),
    };

    spec.labels = {
        {"acc.controller.instance_id", std::string{instanceId}},
        {"acc.controller.role",        "memreclaim"},
    };
    return spec;
}

// =========================================================================
// InstanceService — implementation
// =========================================================================

namespace {

// Status string constants. Stored in the DB column as plain TEXT — kept
// here as a single source so the state machine and SPA agree.
constexpr std::string_view kStatusCreated = "created";
constexpr std::string_view kStatusRunning = "running";
constexpr std::string_view kStatusPaused  = "paused";
constexpr std::string_view kStatusStopped = "stopped";

// Compose the on-disk config dir for an instance.
fs::path configDirFor(const fs::path& root, std::string_view instanceId)
{
    return root / std::string{instanceId};
}

// Resolve owner username for response shaping. Returns nullopt if user_id
// is null or the user was deleted (foreign-key SET NULL clears the row).
std::optional<std::string> lookupOwnerUsername(
    acc::db::Connection& conn, const std::optional<std::int64_t>& userId)
{
    if (!userId.has_value()) return std::nullopt;
    auto u = acc::db::findUserById(conn, *userId);
    if (!u.has_value()) return std::nullopt;
    return u->username;
}

InstanceSummary rowToSummary(const acc::db::InstanceRow& r,
                             std::optional<std::string>  ownerUsername)
{
    InstanceSummary s;
    s.id        = r.id;
    s.name      = r.name;
    s.status    = r.status;
    s.udpPort   = static_cast<std::uint16_t>(r.udpPort);
    s.tcpPort   = static_cast<std::uint16_t>(r.tcpPort);
    s.createdAt = r.createdAt;
    s.ownerUsername = std::move(ownerUsername);
    return s;
}

}  // namespace

InstanceService::InstanceService(ServiceDeps deps)
    : deps_{std::move(deps)}
{
    if (!deps_.now) {
        deps_.now = []() -> std::int64_t {
            const auto t = std::chrono::system_clock::now().time_since_epoch();
            return std::chrono::duration_cast<std::chrono::seconds>(t).count();
        };
    }
}

drogon::Task<InstanceDetail> InstanceService::create(
    const CreateInstanceRequest& req,
    std::optional<std::int64_t>  ownerUserId)
{
    // ---- Input validation ----
    if (!isValidInstanceName(req.name)) {
        throw InstanceConflictError(
            "invalid instance name (1-64 chars, [A-Za-z0-9._-])");
    }
    if (req.config.settings.serverName.empty()) {
        // accServer refuses to start without one; surface here so the
        // operator gets a 400 instead of a cryptic Wine log later.
        throw InstanceConflictError("config.settings.serverName is required");
    }

    auto conn = deps_.connectionFactory();
    if (!conn) {
        throw std::runtime_error("db connection unavailable");
    }

    // ---- Max-instance cap ----
    // Reject creation when the aggregate instance count has reached the
    // configured cap. Bounds worst-case host load to:
    //   maxInstances * per-instance-resource-limits.
    // We read the full list rather than a COUNT(*) so the check and the
    // name-uniqueness check below share one DB round-trip.
    const auto existing = acc::db::listInstances(*conn);
    if (deps_.maxInstances > 0 &&
        static_cast<int>(existing.size()) >= deps_.maxInstances) {
        throw InstanceConflictError(
            "instance limit reached (" +
            std::to_string(deps_.maxInstances) + ")");
    }

    // ---- Name uniqueness (cheap pre-check) ----
    for (const auto& row : existing) {
        if (row.name == req.name) {
            throw InstanceConflictError("name already in use: " + req.name);
        }
    }

    // ---- Port allocation ----
    auto ports = acc::db::allocateNextPortPair(*conn, deps_.basePort,
                                                deps_.maxPortSlots);
    if (!ports.has_value()) {
        throw InstancePortExhaustion();
    }
    const auto udpPort = static_cast<std::uint16_t>(ports->first);
    const auto tcpPort = static_cast<std::uint16_t>(ports->second);

    // Generate id + config dir path up front so rollback knows what to
    // tear down at every step.
    const std::string id = generateInstanceUuid();
    const fs::path    cfgDir = configDirFor(deps_.configRoot, id);

    // Two distinct per-instance bearer tokens. Both 256-bit, persisted on
    // the DB row, handed to the sidecar via separate env vars.
    //
    //   callbackToken  — sidecar -> controller. Goes out in the sidecar's
    //                    LAZYTAINER_CALLBACK_TOKEN env; the wake-proxy
    //                    sends it as X-Lazytainer-Token on every
    //                    /api/internal/.../pause|wake POST. Stored in
    //                    `instances.internal_token`.
    //   controlToken   — controller -> sidecar. Sent by the controller in
    //                    notifyWakeProxyControl's X-Lazytainer-Token
    //                    header; the wake-proxy's control_http server
    //                    validates against its WAKE_PROXY_CONTROL_TOKEN
    //                    env. Stored in `instances.control_token`
    //                    (migration 0003). Splitting the two directions
    //                    closes the confused-deputy (security review N5,
    //                    2026-05-23): observing one token cannot enable
    //                    replay against the reverse endpoint.
    const std::string callbackToken = generateCallbackToken();
    const std::string controlToken  = generateCallbackToken();

    // Merge requested port pair into the config so the on-disk
    // configuration.json matches what the container actually binds.
    acc::instance::InstanceConfig cfg = req.config;
    cfg.configuration.udpPort = static_cast<int32_t>(udpPort);
    cfg.configuration.tcpPort = static_cast<int32_t>(tcpPort);

    // Rollback bookkeeping. We can't `co_await` inside a catch handler
    // (C++ coroutines forbid it), so the create() flow is rewritten as a
    // linear sequence of try/catch blocks where each step records what it
    // achieved on success; the final "tail" rollback is executed *outside*
    // any catch block by branching on these flags.
    bool wroteConfig = false;
    std::string netholderId;     // populated only when lobbyKeepaliveEnabled
    std::string sidecarId;
    std::string containerId;
    std::exception_ptr failure;

    // ---- 1. Write config to disk ----
    try {
        acc::instance::writeInstanceConfig(cfgDir, cfg);
        wroteConfig = true;
    } catch (...) {
        failure = std::current_exception();
    }

    // ---- 2. Spawn netholder (keepalive only) ----
    // The Kubernetes-style pause container that owns the shared netns the
    // iptables-init and the game container both join. Must come FIRST so the
    // init container has a netns to attach to and so the netns is up when the
    // wake-proxy joins the same bridge.
    if (!failure && deps_.lobbyKeepaliveEnabled) {
        try {
            const auto spec = buildNetholderSpec(
                id, deps_.netholderImage, deps_.instanceNetwork);
            auto inspect = co_await deps_.docker->createContainer(spec);
            netholderId = inspect.id;
            if (netholderId.empty()) {
                throw std::runtime_error("docker createContainer returned empty netholder id");
            }
            co_await deps_.docker->startContainer(netholderId);
        } catch (...) {
            failure = std::current_exception();
        }
    }

    // ---- 3. Spawn sidecar ----
    // Reordered relative to the pre-keepalive flow: the sidecar must be DNS-
    // registered on the bridge BEFORE the init container runs, since the init
    // resolves "wake-proxy-<id>" to find the DNAT target. targetContainerId
    // is vestigial (never read), so spawning the sidecar before the game
    // container is created costs nothing.
    if (!failure) {
        try {
            acc::lazytainer::SidecarConfig scfg;
            scfg.instanceId        = id;
            scfg.udpPort           = udpPort;
            scfg.tcpPort           = tcpPort;
            scfg.netInterface      = deps_.hostNetInterface;  // dead under wake-proxy (see config.hpp)
            scfg.network           = deps_.instanceNetwork;
            // With keepalive on the game container shares the netholder's
            // netns and has no DNS entry of its own — point the sidecar's
            // upstream at the netholder, which DOES have a DNS entry.
            if (deps_.lobbyKeepaliveEnabled) {
                scfg.upstreamHost = std::string{"netholder-"} + id;
            }
            if (!deps_.controllerInternalUrl.empty()) {
                // Loopback callback path — sidecar POSTs us instead of
                // touching Docker directly. Keeps the DB authoritative.
                // Token-gated: handlers.cpp validates the X-Lazytainer-
                // Token header against the matching row.
                scfg.pauseCallbackUrl =
                    deps_.controllerInternalUrl
                    + "/api/internal/instances/" + id + "/pause";
                scfg.wakeCallbackUrl =
                    deps_.controllerInternalUrl
                    + "/api/internal/instances/" + id + "/wake";
                scfg.callbackToken = callbackToken;
                scfg.controlToken  = controlToken;
            }
            if (req.idleTimeoutSeconds.has_value()) {
                scfg.inactiveTimeout =
                    std::chrono::seconds{*req.idleTimeoutSeconds};
            }
            if (req.pollRateSeconds.has_value()) {
                scfg.pollRate =  // dead under wake-proxy (see config.hpp)
                    std::chrono::seconds{*req.pollRateSeconds};
            }
            sidecarId = co_await deps_.sidecar->spawn(scfg);
        } catch (...) {
            failure = std::current_exception();
        }
    }

    // ---- 4. Run iptables-init (keepalive only) ----
    // Joins the netholder's netns with CAP_NET_ADMIN, installs the OUTPUT
    // DNAT rule that redirects accServer's outbound TCP to Kunos:909 into
    // the wake-proxy's KUNOS_RELAY_LISTEN, then exits. Polls inspect since
    // we don't have a dedicated `wait` primitive on IDockerClient; the
    // init exits within ms in the happy path, so 20s is generously safe.
    if (!failure && deps_.lobbyKeepaliveEnabled) {
        try {
            const auto initSpec = buildIptablesInitSpec(
                id, deps_.iptablesInitImage,
                std::string{"wake-proxy-"} + id);
            auto initInspect = co_await deps_.docker->createContainer(initSpec);
            const std::string initId = initInspect.id;
            if (initId.empty()) {
                throw std::runtime_error("iptables-init createContainer returned empty id");
            }
            co_await deps_.docker->startContainer(initId);

            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds{20};
            bool exited = false;
            int  exitCode = 0;
            while (std::chrono::steady_clock::now() < deadline) {
                try {
                    auto ins = co_await deps_.docker->inspectContainer(initId);
                    if (!ins.state.running) {
                        exitCode = ins.state.exitCode;
                        exited = true;
                        break;
                    }
                } catch (const acc::docker::DockerNotFound&) {
                    // autoRemove fired after a clean exit — we lose the exit
                    // code but the only thing setup.sh does after the iptables
                    // call is exit 0, so we treat this as success.
                    exited = true;
                    break;
                }
                co_await drogon::sleepCoro(drogon::app().getLoop(), 0.2);
            }
            if (!exited) {
                throw std::runtime_error("iptables-init did not exit within 20s");
            }
            if (exitCode != 0) {
                throw std::runtime_error(
                    "iptables-init exited with code "
                    + std::to_string(exitCode));
            }
        } catch (...) {
            failure = std::current_exception();
        }
    }

    // ---- 5. Create Docker game container (NOT started) ----
    // When keepalive is enabled, NetworkMode flips to container:netholder-<id>
    // so the game container inherits the netholder's netns (and its iptables
    // rule) without holding NET_ADMIN itself.
    if (!failure) {
        try {
            const std::string networkMode = deps_.lobbyKeepaliveEnabled
                ? (std::string{"container:netholder-"} + id)
                : deps_.instanceNetwork;
            const auto spec = buildAccContainerSpec(
                id, deps_.accImage, udpPort, tcpPort, cfgDir,
                deps_.accBinaryHostPath,
                deps_.instanceMemoryBytes,
                deps_.instanceNanoCpus,
                deps_.instancePidsLimit,
                deps_.containerLogMaxSize,
                deps_.containerLogMaxFiles,
                deps_.instanceReadonlyRootfs,
                networkMode);
            auto inspect = co_await deps_.docker->createContainer(spec);
            containerId = inspect.id;
            if (containerId.empty()) {
                throw std::runtime_error(
                    "docker createContainer returned empty id");
            }
        } catch (...) {
            failure = std::current_exception();
        }
    }

    // ---- 6. Insert DB row ----
    if (!failure) {
        try {
            acc::db::InstanceRow row;
            row.id                 = id;
            row.name               = req.name;
            row.containerId        = containerId;
            row.sidecarContainerId = sidecarId;
            row.udpPort            = udpPort;
            row.tcpPort            = tcpPort;
            row.status             = std::string{kStatusCreated};
            row.createdAt          = deps_.now();
            row.updatedAt          = row.createdAt;
            row.configDir          = cfgDir.string();
            row.ownerUserId        = ownerUserId;
            row.internalToken      = callbackToken;
            row.controlToken       = controlToken;
            acc::db::insertInstance(*conn, row);

            InstanceDetail detail;
            detail.summary = rowToSummary(
                row, lookupOwnerUsername(*conn, ownerUserId));
            detail.config             = cfg;
            detail.containerId        = containerId;
            detail.sidecarContainerId = sidecarId;
            co_return detail;
        } catch (...) {
            failure = std::current_exception();
        }
    }

    // ---- Tail: rollback any partial state in reverse order ----
    // We are NOT in a catch handler at this point — we deliberately
    // pulled the failure pointer out so the co_await chain below is
    // valid C++20.
    if (!sidecarId.empty()) {
        try {
            co_await deps_.sidecar->destroy(sidecarId);
        } catch (const std::exception& ex) {
            LOG_WARN << "rollback: sidecar destroy failed: " << ex.what();
        }
    }
    if (!containerId.empty()) {
        try {
            co_await deps_.docker->removeContainer(containerId,
                                                    /*force=*/true);
        } catch (const std::exception& ex) {
            LOG_WARN << "rollback: container remove failed: " << ex.what();
        }
    }
    if (!netholderId.empty()) {
        try {
            co_await deps_.docker->removeContainer(netholderId,
                                                    /*force=*/true);
        } catch (const std::exception& ex) {
            LOG_WARN << "rollback: netholder remove failed: " << ex.what();
        }
    }
    if (wroteConfig) {
        std::error_code ec;
        fs::remove_all(cfgDir, ec);
        if (ec) {
            LOG_WARN << "rollback: remove_all(" << cfgDir.string()
                     << ") failed: " << ec.message();
        }
    }
    std::rethrow_exception(failure);
}

namespace {
// Forward declarations so start() can fire the same wake-proxy notifier
// that pause()/wake() use (the full definitions live below to keep their
// long rationale comments next to the other callers). See that block for
// the fire-and-tolerant semantics and token model. `isValidInstanceIdForUrl`
// is public (declared in service.hpp) so it has no forward decl here.
drogon::Task<void> notifyWakeProxyControl(std::string instanceId,
                                          std::string token,
                                          std::string verb);
std::string pickControlToken(const acc::db::InstanceRow& row);
}  // namespace

drogon::Task<void> InstanceService::start(std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) throw InstanceNotFound(std::string{id});

    if (row->status == kStatusRunning) {
        throw InstanceConflictError("instance already running");
    }
    if (row->status == kStatusPaused) {
        // Caller should use /wake — surfacing the right verb in the error
        // saves an SPA round-trip.
        throw InstanceConflictError("instance is paused; use /wake instead");
    }
    if (!row->containerId.has_value()) {
        throw std::runtime_error("instance has no container id");
    }

    co_await deps_.docker->startContainer(*row->containerId);

    row->status    = std::string{kStatusRunning};
    row->updatedAt = deps_.now();
    acc::db::updateInstance(*conn, *row);

    // Begin streaming this container's docker logs into the event bus so the
    // WS /ws/instance/<id>/logs endpoint has something to deliver. No-op when
    // the hook isn't wired (unit tests).
    if (deps_.onInstanceStarted) {
        deps_.onInstanceStarted(std::string{id}, *row->containerId);
    }

    // Reset the wake-proxy's relay state on every start. Rationale:
    //
    //   Stop while paused → `relay.paused` stays true (we don't unwind it in
    //   stop(), to preserve the verified-working stop teardown sequence:
    //   docker stop → ACC's TCP closes → relay's upstream pump exits → Kunos
    //   drops the listing). Then on a subsequent start(), accServer opens a
    //   fresh TCP (DNAT'd into the relay) → relay.handle() Dials a fresh
    //   upstream to Kunos. But with `relay.paused` still true,
    //   `copyUpstreamToClient` silently drops bytes from Kunos — including
    //   the 4-byte registration ack — which can stall accServer's fresh
    //   registration handshake until some other inbound traffic flips the
    //   flag back via OnInbound.
    //
    //   Firing the wake notifier here is idempotent (Wake/ForceWake are
    //   no-ops when already not-paused) and cheap — a 4s-budget POST to
    //   wake-proxy-<id>:9091 on the bridge, errors logged + swallowed by
    //   notifyWakeProxyControl. Guarded by lobbyKeepaliveEnabled +
    //   internalToken so we don't time out against non-keepalive sidecars.
    if (deps_.lobbyKeepaliveEnabled) {
        if (auto tok = pickControlToken(*row); !tok.empty()) {
            co_await notifyWakeProxyControl(std::string{id},
                                             std::move(tok),
                                             "wake");
        }
    }
    co_return;
}

// isValidInstanceIdForUrl — declared in service.hpp; the perimeter check
// for every wake-proxy URL construction. instanceId is server-generated
// UUID v4 (RAND_bytes -> RFC 4122 string) so in practice it only contains
// [0-9a-f-], but a defensive recheck avoids a future SSRF if any other
// code path ever feeds non-UUID strings here (security review N3,
// 2026-05-23). Constraint matches RFC 4122 v4 shape: 36 chars, lowercase
// hex + four dashes at the canonical positions.
bool isValidInstanceIdForUrl(std::string_view id)
{
    if (id.size() != 36) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const char c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

namespace {
// Per-instance HttpClient cache. Drogon's HttpClient keeps a keep-alive
// pool internally, so retaining one client per wake-proxy URL avoids the
// dial/teardown cost on every UI pause/wake/start. The map is keyed by
// instance UUID (the URL host varies only by `wake-proxy-<id>`) and is
// guarded by a small mutex — these calls are user-driven (≤1/sec/instance
// realistically), so a global lock is fine.
//
// Cleanup: an instance delete removes the row but we don't proactively
// evict the client; the next HTTP call will fail (DNS NXDOMAIN) which is
// already swallowed by the surrounding try/catch. Map size is bounded by
// the maxInstances cap (default 10), so leaking entries is harmless.
std::mutex                                                       g_wpClientMu;
std::unordered_map<std::string, drogon::HttpClientPtr>          g_wpClientCache;

drogon::HttpClientPtr getOrCreateWakeProxyClient(const std::string& instanceId)
{
    const std::string url = "http://wake-proxy-" + instanceId + ":9091";
    std::lock_guard<std::mutex> lock(g_wpClientMu);
    auto& slot = g_wpClientCache[instanceId];
    if (!slot) {
        slot = drogon::HttpClient::newHttpClient(url);
    }
    return slot;
}

// notifyWakeProxyControl drives the sidecar's /pause or /wake HTTP endpoint
// so the wake-proxy's relay engages the keepalive heartbeat (or releases it)
// in lockstep with controller-initiated transitions. Without this, a UI
// pause freezes the game container while the wake-proxy stays in pass-
// through mode — upstream goes silent and Kunos drops the listing.
//
// Fire-and-tolerant: HTTP errors are logged + swallowed because (a) the DB
// transition has already succeeded, and (b) the wake-proxy's own idle
// detection eventually self-heals. Token-gated server-side (see
// udp-wake-proxy/control_http.go); we forward the per-instance CONTROL
// token in X-Lazytainer-Token (distinct from internalToken — see N5).
//
// Perf P1 (2026-05-23 review): HttpClient is fetched from a per-instance
// cache so the connection-reuse path Drogon already implements actually
// gets to operate — previously this allocated, DNS-resolved, and dialed on
// every call.
drogon::Task<void> notifyWakeProxyControl(std::string instanceId,
                                          std::string token,
                                          std::string verb)
{
    if (!isValidInstanceIdForUrl(instanceId)) {
        // Reject before constructing any URL. A malformed id here should
        // never happen in production (UUIDs are server-generated) but a
        // defensive bail prevents any future SSRF from a poisoned DB row.
        LOG_WARN << "notifyWakeProxyControl: rejecting non-UUID instanceId";
        co_return;
    }
    try {
        auto client = getOrCreateWakeProxyClient(instanceId);
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath("/" + verb);
        req->addHeader("X-Lazytainer-Token", token);
        auto resp = co_await client->sendRequestCoro(std::move(req), 4.0);
        if (resp && resp->getStatusCode() >= drogon::k400BadRequest) {
            LOG_WARN << "notifyWakeProxyControl " << verb
                     << ": HTTP " << resp->getStatusCode();
        }
    } catch (const std::exception& ex) {
        LOG_WARN << "notifyWakeProxyControl " << verb << ": " << ex.what();
    }
    co_return;
}

// pickControlToken returns the bearer token the controller should present
// when calling the wake-proxy's control endpoint. Prefer the dedicated
// `controlToken` (migration 0003); fall back to `internalToken` for rows
// created before the split — that legacy path still works because pre-0003
// sidecars run with `WAKE_PROXY_CONTROL_TOKEN` env unset, and main.go's
// fallback lets the relay accept `LAZYTAINER_CALLBACK_TOKEN` as the
// control token too. Empty return => skip the notify entirely.
std::string pickControlToken(const acc::db::InstanceRow& row)
{
    if (row.controlToken.has_value() && !row.controlToken->empty()) {
        return *row.controlToken;
    }
    if (row.internalToken.has_value()) {
        return *row.internalToken;
    }
    return {};
}
}  // namespace

drogon::Task<void> InstanceService::pause(std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) throw InstanceNotFound(std::string{id});

    if (row->status == kStatusPaused) {
        throw InstanceConflictError("instance is already paused");
    }
    if (row->status != kStatusRunning) {
        throw InstanceConflictError(
            "can only pause a running instance (current: " + row->status + ")");
    }
    if (!row->containerId.has_value()) {
        throw std::runtime_error("instance has no container id");
    }

    co_await deps_.docker->pauseContainer(*row->containerId);

    row->status    = std::string{kStatusPaused};
    row->updatedAt = deps_.now();
    acc::db::updateInstance(*conn, *row);

    // Opt-in: trigger cgroup-v2 memory.reclaim to evict the paused
    // instance's RSS to swap immediately rather than waiting for organic
    // memory pressure. Fire-and-tolerant — a sidecar failure leaves
    // RAM resident, which is the same observable state as having
    // memReclaim off. See acc-memreclaim/README.md for the hardening
    // posture; the spawn happens AFTER `docker pause` succeeds so the
    // target cgroup is frozen (no thrashing risk on active pages).
    if (deps_.memReclaimEnabled && !deps_.memReclaimImage.empty()) {
        co_await reclaimPausedInstance(std::string{id}, *row->containerId);
    }

    // Tell the wake-proxy to start the lobby-session heartbeat. Only fires
    // under keepalive — non-keepalive sidecars have no control HTTP server
    // and we'd just be timing out.
    if (deps_.lobbyKeepaliveEnabled) {
        if (auto tok = pickControlToken(*row); !tok.empty()) {
            co_await notifyWakeProxyControl(std::string{id},
                                             std::move(tok),
                                             "pause");
        }
    }
    co_return;
}

drogon::Task<void> InstanceService::reclaimPausedInstance(
    std::string instanceId, std::string targetContainerId)
{
    if (deps_.memReclaimImage.empty()) {
        co_return;
    }
    // Defensive: only spawn if the target container id looks like a real
    // Docker container id (64 hex chars). The cgroup path we hand the
    // sidecar's bind mount is constructed from this string verbatim; we
    // refuse anything that could escape into a different filesystem path.
    const bool idLooksValid =
        targetContainerId.size() == 64 &&
        std::all_of(targetContainerId.begin(), targetContainerId.end(),
                    [](char c) {
                        return (c >= '0' && c <= '9') ||
                               (c >= 'a' && c <= 'f');
                    });
    if (!idLooksValid) {
        LOG_WARN << "memreclaim: refusing non-hex64 target container id";
        co_return;
    }

    // Best-effort pre-clean of a leftover container with the deterministic
    // name. Matches the netholder-recovery + iptables-init patterns —
    // autoRemove cleans the happy path, but a previous in-flight crash
    // could leave a name conflict for our create.
    const std::string sidecarName =
        std::string{"memreclaim-"} + instanceId;
    try {
        co_await deps_.docker->removeContainer(sidecarName, /*force=*/true);
    } catch (const acc::docker::DockerNotFound&) {
        // expected on the common path
    } catch (const std::exception& ex) {
        LOG_WARN << "memreclaim: pre-clean " << sidecarName
                 << " failed (continuing): " << ex.what();
    }

    try {
        const auto spec = buildMemReclaimSpec(
            instanceId, targetContainerId, deps_.memReclaimImage);
        auto inspect = co_await deps_.docker->createContainer(spec);
        if (inspect.id.empty()) {
            LOG_WARN << "memreclaim: createContainer returned empty id for "
                     << instanceId;
            co_return;
        }
        co_await deps_.docker->startContainer(inspect.id);

        // Reclaim is bounded by the kernel walking the cgroup's LRU. For
        // a 50-MiB paused container this finishes within a few ms; we
        // give 10 s as a generous ceiling. A timeout here means the
        // kernel is unusually busy or the binary hung — either way the
        // pause itself already succeeded, so we log and return.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (std::chrono::steady_clock::now() < deadline) {
            try {
                auto ins = co_await deps_.docker->inspectContainer(inspect.id);
                if (!ins.state.running) {
                    if (ins.state.exitCode != 0) {
                        LOG_WARN << "memreclaim: exited with code "
                                 << ins.state.exitCode
                                 << " for instance " << instanceId;
                    }
                    co_return;
                }
            } catch (const acc::docker::DockerNotFound&) {
                // autoRemove fired after clean exit — treat as success.
                co_return;
            }
            co_await drogon::sleepCoro(drogon::app().getLoop(), 0.2);
        }
        LOG_WARN << "memreclaim: did not exit within 10s for instance "
                 << instanceId;
    } catch (const std::exception& ex) {
        LOG_WARN << "memreclaim: spawn failed for " << instanceId
                 << ": " << ex.what();
    }
    co_return;
}

drogon::Task<void> InstanceService::wake(std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) throw InstanceNotFound(std::string{id});

    if (row->status != kStatusPaused) {
        throw InstanceConflictError(
            "can only wake a paused instance (current: " + row->status + ")");
    }
    if (!row->containerId.has_value()) {
        throw std::runtime_error("instance has no container id");
    }

    co_await deps_.docker->unpauseContainer(*row->containerId);

    row->status    = std::string{kStatusRunning};
    row->updatedAt = deps_.now();
    acc::db::updateInstance(*conn, *row);

    // Symmetric to pause(): release the keepalive heartbeat so accServer's
    // existing TCP to Kunos resumes pass-through forwarding.
    if (deps_.lobbyKeepaliveEnabled) {
        if (auto tok = pickControlToken(*row); !tok.empty()) {
            co_await notifyWakeProxyControl(std::string{id},
                                             std::move(tok),
                                             "wake");
        }
    }
    co_return;
}

drogon::Task<void> InstanceService::stop(std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) throw InstanceNotFound(std::string{id});

    if (row->status == kStatusStopped || row->status == kStatusCreated) {
        // Idempotency: a stop on an already-stopped instance is a no-op.
        // We don't even update updated_at — the user-visible state is
        // unchanged.
        co_return;
    }
    if (!row->containerId.has_value()) {
        throw std::runtime_error("instance has no container id");
    }

    // architecture.md: 30s SIGTERM grace, then SIGKILL. The Docker daemon
    // applies the SIGKILL itself once `t` elapses.
    try {
        co_await deps_.docker->stopContainer(*row->containerId,
                                              std::chrono::seconds{30});
    } catch (const acc::docker::DockerNotFound&) {
        // Container vanished between status check and stop — treat as done.
    }

    row->status    = std::string{kStatusStopped};
    row->updatedAt = deps_.now();
    acc::db::updateInstance(*conn, *row);

    // Container is down; its log follow-stream has ended. Cancel the tail so
    // it doesn't spin in reconnect backoff against a stopped container.
    if (deps_.onInstanceStopped) {
        deps_.onInstanceStopped(std::string{id});
    }
    co_return;
}

drogon::Task<bool> InstanceService::remove(std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) {
        // Idempotent delete — handler maps the false return to 204.
        co_return false;
    }

    // Ensure the container is stopped before we remove it. We don't reuse
    // stop() because the state-machine guard there throws on
    // already-stopped/created — here we want to swallow that case.
    if (row->containerId.has_value() &&
        (row->status == kStatusRunning || row->status == kStatusPaused)) {
        try {
            co_await deps_.docker->stopContainer(*row->containerId,
                                                  std::chrono::seconds{30});
        } catch (const acc::docker::DockerNotFound&) {
            // Already gone — fine.
        } catch (const std::exception& ex) {
            // Force-remove next; log so an operator can see the cause.
            LOG_WARN << "remove: stopContainer failed: " << ex.what();
        }
    }

    // Remove sidecar first — it's the one that might still hold a refcount
    // on the ACC container's network namespace. destroy() is idempotent.
    if (row->sidecarContainerId.has_value()) {
        try {
            co_await deps_.sidecar->destroy(*row->sidecarContainerId);
        } catch (const std::exception& ex) {
            LOG_WARN << "remove: sidecar destroy failed: " << ex.what();
        }
    }

    if (row->containerId.has_value()) {
        try {
            co_await deps_.docker->removeContainer(*row->containerId,
                                                    /*force=*/true);
        } catch (const acc::docker::DockerNotFound&) {
            // Already gone — fine.
        } catch (const std::exception& ex) {
            LOG_WARN << "remove: removeContainer failed: " << ex.what();
        }
    }

    // Stop+remove the lobby-keepalive netholder if one exists for this
    // instance. We don't track netholder ids in the DB — looking up by the
    // deterministic name (`netholder-<id>`) and tolerating DockerNotFound
    // makes this idempotent for instances created without keepalive too.
    {
        const std::string netholderName = std::string{"netholder-"} + std::string{id};
        try {
            co_await deps_.docker->removeContainer(netholderName, /*force=*/true);
        } catch (const acc::docker::DockerNotFound&) {
            // No netholder for this instance — non-keepalive path.
        } catch (const std::exception& ex) {
            LOG_WARN << "remove: netholder remove failed: " << ex.what();
        }
    }

    // Delete on-disk config dir + DB row. We don't try to be transactional
    // across DB + FS — the audit log will record the delete, and an FS
    // leftover is recoverable by re-running the delete.
    std::error_code ec;
    fs::remove_all(row->configDir, ec);
    if (ec) {
        LOG_WARN << "remove: remove_all(" << row->configDir
                 << ") failed: " << ec.message();
    }
    acc::db::deleteInstance(*conn, id);

    // Drop any running tail + its bus for this (now gone) instance.
    if (deps_.onInstanceStopped) {
        deps_.onInstanceStopped(std::string{id});
    }
    co_return true;
}

std::vector<InstanceSummary> InstanceService::list()
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto rows = acc::db::listInstances(*conn);
    std::vector<InstanceSummary> out;
    out.reserve(rows.size());
    for (const auto& r : rows) {
        out.push_back(rowToSummary(r, lookupOwnerUsername(*conn, r.ownerUserId)));
    }
    return out;
}

std::optional<InstanceDetail> InstanceService::get(std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) return std::nullopt;

    InstanceDetail d;
    d.summary = rowToSummary(*row, lookupOwnerUsername(*conn, row->ownerUserId));
    try {
        d.config = acc::instance::readInstanceConfig(row->configDir);
    } catch (const std::exception& ex) {
        // Read failure (missing settings.json after a crash, malformed
        // file, etc.) leaves the config empty in the detail rather than
        // failing the whole GET — the SPA shows "config unreadable" and
        // an operator can re-PUT a valid config.
        LOG_WARN << "get: readInstanceConfig failed for " << row->configDir
                 << ": " << ex.what();
        d.config = acc::instance::InstanceConfig{};
    }
    d.containerId        = row->containerId;
    d.sidecarContainerId = row->sidecarContainerId;
    return d;
}

std::optional<acc::instance::InstanceConfig> InstanceService::getConfig(
    std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) return std::nullopt;
    return acc::instance::readInstanceConfig(row->configDir);
}

std::optional<std::string> InstanceService::getInternalToken(
    std::string_view id)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) return std::nullopt;
    // Legacy pre-0002 rows have NULL in the column — surface as an empty
    // string so the caller can distinguish "no row" (nullopt) from
    // "row exists but no token" (empty).
    return row->internalToken.value_or(std::string{});
}

drogon::Task<void> InstanceService::updateConfig(
    std::string_view id,
    const acc::instance::InstanceConfig& cfg)
{
    auto conn = deps_.connectionFactory();
    if (!conn) throw std::runtime_error("db connection unavailable");
    auto row = acc::db::findInstanceById(*conn, id);
    if (!row.has_value()) throw InstanceNotFound(std::string{id});

    // accServer reads config only on (re)start. Allowing edits on a
    // running/created-but-uninitialised instance would create the false
    // impression that the change took effect — so we hard-refuse anything
    // other than "stopped" or "paused".
    if (row->status != kStatusStopped && row->status != kStatusPaused) {
        throw InstanceConflictError(
            "config edits require status=stopped or status=paused (current: "
            + row->status + ")");
    }

    // Preserve allocated port pair — the SPA passes back the entire config
    // shape, and accidental port-pair drift here would break the port
    // reservation table (DB unique index would also catch a duplicate at
    // the next allocateNextPortPair, but the symptom is loud and remote).
    acc::instance::InstanceConfig updated = cfg;
    updated.configuration.udpPort = row->udpPort;
    updated.configuration.tcpPort = row->tcpPort;

    // "Leave password unchanged" merge — the SPA receives passwords scrubbed
    // to "" via stripPasswordsFromResponse and round-trips them empty on
    // save. Read the on-disk SettingsConfig and back-fill any empty
    // password field with the existing value before write. Non-empty fields
    // in the incoming payload overwrite. Skip merge if the read fails (e.g.
    // first PUT after a crash that wiped settings.json) — in that case the
    // PUT acts as a full replacement, which is the only safe interpretation
    // when the prior state is unrecoverable.
    try {
        auto existing = acc::instance::readInstanceConfig(row->configDir);
        mergePasswordsFromExisting(updated.settings, existing.settings);
    } catch (const std::exception& ex) {
        LOG_WARN << "updateConfig: readInstanceConfig failed for "
                 << row->configDir
                 << ": " << ex.what()
                 << " — skipping password merge (full replacement)";
    }

    acc::instance::writeInstanceConfig(row->configDir, updated);

    row->updatedAt = deps_.now();
    acc::db::updateInstance(*conn, *row);
    co_return;
}

}  // namespace acc::api::instances
