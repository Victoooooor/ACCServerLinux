// SPDX-License-Identifier: Apache-2.0
//
// Implementation of acc::lazytainer::SidecarManager. See sidecar.hpp for
// the contract.
//
// The interesting work here is buildSpec(): it lifts a SidecarConfig into
// the exact ContainerCreateSpec docs/architecture.md prescribes. Everything
// else (spawn / recreate / destroy / isRunning) is a small wrapper over
// the docker::Client coroutines, with idempotency baked into destroy().

#include "lazytainer/sidecar.hpp"

#include "docker/errors.hpp"
#include "docker/types.hpp"

#include <drogon/utils/coroutine.h>

#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace acc::lazytainer {

namespace {

// Render a chrono::seconds as a bare integer-second string for env vars.
std::string secondsAsString(std::chrono::seconds s)
{
    return std::to_string(s.count());
}

// Port as decimal string for env vars.
std::string portAsString(std::uint16_t port)
{
    return std::to_string(port);
}

}  // namespace

SidecarManager::SidecarManager(acc::docker::Client&  docker,
                               std::string           imageRef,
                               SidecarResourceLimits limits,
                               std::string           logMaxSize,
                               std::string           logMaxFiles)
    : docker_(docker)
    , imageRef_(std::move(imageRef))
    , limits_(limits)
    , logMaxSize_(std::move(logMaxSize))
    , logMaxFiles_(std::move(logMaxFiles))
{
}

acc::docker::ContainerCreateSpec SidecarManager::buildSpec(
    const SidecarConfig& cfg) const
{
    acc::docker::ContainerCreateSpec spec;

    // ---- Top-level / Config ----
    spec.image = imageRef_;
    // Deterministic name: wake-proxy-<instanceId>.
    // Lets `docker ps --filter name=wake-proxy-...` work without the DB.
    spec.name = "wake-proxy-" + cfg.instanceId;

    // ---- Environment ----
    // The wake-proxy reads its config entirely from env vars:
    //
    //   PROXY_UPSTREAM_HOST — Docker-DNS name of the ACC instance container
    //                         on the shared acc-instances bridge. The proxy
    //                         NATs UDP and forwards TCP to this host.
    //
    //   PROXY_LISTEN_UDP/TCP    — the port numbers the proxy listens on.
    //   PROXY_UPSTREAM_UDP/TCP  — the port numbers on the upstream instance.
    //                             (same values as the listen ports; instance
    //                             uses the same port pair on the bridge).
    //
    //   PROXY_IDLE_TIMEOUT  — seconds of no traffic before the pause callback
    //                         fires. Matches the SidecarConfig::inactiveTimeout.
    //
    //   LAZYTAINER_WAKE_CALLBACK_URL  — existing controller endpoint; the
    //   LAZYTAINER_PAUSE_CALLBACK_URL   proxy reuses these env names (controller
    //   LAZYTAINER_CALLBACK_TOKEN       already emits them) to avoid churn.
    //
    // The proxy needs NO Docker access — pause/wake is delegated to the
    // controller via the token-gated HTTP callbacks above. DOCKER_HOST is
    // therefore intentionally absent.
    const std::string upstreamHost = cfg.upstreamHost.empty()
        ? std::string{"acc-instance-"} + cfg.instanceId
        : cfg.upstreamHost;
    spec.env = {
        std::string{"PROXY_UPSTREAM_HOST="} + upstreamHost,
        std::string{"PROXY_LISTEN_UDP="}    + portAsString(cfg.udpPort),
        std::string{"PROXY_LISTEN_TCP="}    + portAsString(cfg.tcpPort),
        std::string{"PROXY_UPSTREAM_UDP="}  + portAsString(cfg.udpPort),
        std::string{"PROXY_UPSTREAM_TCP="}  + portAsString(cfg.tcpPort),
        std::string{"PROXY_IDLE_TIMEOUT="}  + secondsAsString(cfg.inactiveTimeout),
        // KUNOS_RELAY_LISTEN enables the lobby-session keepalive on a separate
        // TCP listener inside the sidecar. The matching instance-side iptables
        // OUTPUT DNAT (set up by the acc-server-wine entrypoint) redirects
        // accServer's outbound to Kunos:909 here. Port 9090 is bridge-only —
        // never published on the host. See udp-wake-proxy/kunos.go.
        std::string{"KUNOS_RELAY_LISTEN=0.0.0.0:9090"},
        // WAKE_PROXY_CONTROL_LISTEN enables a token-gated HTTP server on the
        // sidecar that lets the controller drive `Force(Pause|Wake)` for
        // operator-initiated transitions (UI pause button). Bridge-internal
        // only — the controller reaches it via Docker DNS on acc-instances.
        std::string{"WAKE_PROXY_CONTROL_LISTEN=0.0.0.0:9091"},
    };
    if (!cfg.wakeCallbackUrl.empty()) {
        spec.env.emplace_back(
            std::string{"LAZYTAINER_WAKE_CALLBACK_URL="} + cfg.wakeCallbackUrl);
    }
    if (!cfg.pauseCallbackUrl.empty()) {
        spec.env.emplace_back(
            std::string{"LAZYTAINER_PAUSE_CALLBACK_URL="} + cfg.pauseCallbackUrl);
    }
    // Per-instance bearer token the proxy includes in X-Lazytainer-Token on
    // every OUTBOUND callback (sidecar -> controller). Security note (L1):
    // visible via docker inspect — contained because the game container can
    // no longer reach the socket-proxy once C1 is closed by de-host-net
    // (bridge isolation). See audit-security-selfhosted.md.
    if (!cfg.callbackToken.empty()) {
        spec.env.emplace_back(
            std::string{"LAZYTAINER_CALLBACK_TOKEN="} + cfg.callbackToken);
    }

    // Per-instance bearer token the proxy's control_http server REQUIRES on
    // every INBOUND POST /pause | /wake (controller -> sidecar). DISTINCT
    // from callbackToken to close the confused-deputy: knowing one
    // direction's token does not enable forging the other (security N5,
    // audit 2026-05-23). When empty the wake-proxy's control_http startup
    // path refuses to bind (see main.go: "WAKE_PROXY_CONTROL_LISTEN set but
    // ...TOKEN empty — refusing"), preserving fail-closed semantics.
    if (!cfg.controlToken.empty()) {
        spec.env.emplace_back(
            std::string{"WAKE_PROXY_CONTROL_TOKEN="} + cfg.controlToken);
    }

    // ---- Labels ----
    // Minimal: only the instance-id label for docker ps / operator tooling.
    // The proxy locates the instance by Docker-DNS name (acc-instance-<id>)
    // on the shared bridge, not by label scanning — no lazytainer.group.* needed.
    spec.labels = {
        {"acc.controller.instance_id", cfg.instanceId},
    };

    // ---- HostConfig — network + publish ----
    // The proxy joins the acc-instances bridge so Docker DNS resolves
    // acc-instance-<id> to the ACC container. The proxy publishes the host
    // ports — the ACC instance container itself has no host portBindings.
    //
    // Port bindings: host 0.0.0.0:<port> -> container <port>/<proto>.
    // Empty hostIp = bind on all interfaces (0.0.0.0).
    spec.networkMode = cfg.network;
    {
        acc::docker::ContainerPort udpKey{cfg.udpPort, "udp"};
        acc::docker::ContainerPort tcpKey{cfg.tcpPort, "tcp"};
        acc::docker::PortBinding   udpBind{"", portAsString(cfg.udpPort)};
        acc::docker::PortBinding   tcpBind{"", portAsString(cfg.tcpPort)};
        spec.portBindings[udpKey] = {udpBind};
        spec.portBindings[tcpKey] = {tcpBind};
    }

    // ---- Hardening (H2/H4/M1/M5 — all carried forward) ----
    //
    //   capDrop=ALL             — discard every default Linux capability.
    //                             The proxy is a static Go binary; it needs
    //                             no shell/setuid/raw-socket caps.
    //   capAdd=(none)           — ports are >1024, no NET_RAW/NET_ADMIN needed.
    //   securityOpt no-new-priv — blocks setuid escalation (same as instance).
    //   user 65534:65534        — "nobody"; distinct from the ACC uid 1000.
    spec.capDrop     = {"ALL"};
    // capAdd intentionally empty — proxy needs no capabilities re-added.
    spec.securityOpt = {"no-new-privileges:true"};
    spec.user        = "65534:65534";

    // `unless-stopped` so a host reboot brings the sidecar back without
    // the controller having to track it across boots — the controller
    // reconciles on startup, but this avoids a wake-the-server gap.
    spec.restartPolicy =
        acc::docker::RestartPolicy{"unless-stopped", /*maximumRetryCount=*/0};

    // Disk-exhaustion guard (M1): cap sidecar stdout/stderr log files.
    if (!logMaxSize_.empty() || !logMaxFiles_.empty()) {
        acc::docker::ContainerLogConfig lc;
        lc.driver = "json-file";
        if (!logMaxSize_.empty())  lc.opts.emplace_back("max-size",  logMaxSize_);
        if (!logMaxFiles_.empty()) lc.opts.emplace_back("max-file",  logMaxFiles_);
        spec.logConfig = std::move(lc);
    }

    // M5 hardening: the wake-proxy is stateless — it persists nothing to
    // disk and carries no mutable configuration on the rootfs. Lock the
    // rootfs read-only unconditionally. The only writable path the Go
    // binary may need is /tmp (scratch for Go runtime + temporary files,
    // if any). A small tmpfs there is sufficient.
    spec.readonlyRootfs = true;
    spec.tmpfs = {{"/tmp", "size=32m,mode=1777"}};

    // Resource limits (H2) — bound sidecar memory, CPU, and PIDs so a
    // misbehaving or compromised sidecar cannot OOM / fork-bomb the host.
    // Defaults: 64 MiB RAM, 0.1 CPU (100_000_000 ns/s), 64 PIDs.
    // Override via CONTROLLER_SIDECAR_* env vars. Zero disables the limit.
    if (limits_.memoryBytes > 0) {
        spec.memoryBytes = limits_.memoryBytes;
    }
    if (limits_.nanoCpus > 0) {
        spec.nanoCpus = limits_.nanoCpus;
    }
    if (limits_.pidsLimit > 0) {
        spec.pidsLimit = limits_.pidsLimit;
    }

    return spec;
}

drogon::Task<std::string> SidecarManager::spawn(const SidecarConfig& cfg)
{
    const auto spec = buildSpec(cfg);
    auto created = co_await docker_.createContainer(spec);
    co_await docker_.startContainer(created.id);
    co_return created.id;
}

drogon::Task<std::string> SidecarManager::recreate(
    std::string_view oldSidecarId, const SidecarConfig& newCfg)
{
    // Order matters: destroy first so the new container's name (derived
    // from instanceId) is free. Otherwise createContainer hits 409
    // CONFLICT on the deterministic name.
    co_await destroy(oldSidecarId);
    co_return co_await spawn(newCfg);
}

drogon::Task<void> SidecarManager::destroy(std::string_view sidecarId)
{
    // Best-effort stop with a 5-second grace — the wake-proxy is a static
    // Go binary that responds to SIGTERM promptly; 5s is generous headroom.
    // A missing container (404) is treated as success because the caller's
    // goal state ("gone") is already true.
    try {
        co_await docker_.stopContainer(sidecarId, std::chrono::seconds{5});
    } catch (const acc::docker::DockerNotFound&) {
        // already gone — fall through to remove (which will also 404)
    } catch (const acc::docker::DockerConflict&) {
        // already stopped — remove will still proceed
    }

    try {
        co_await docker_.removeContainer(sidecarId, /*force=*/false);
    } catch (const acc::docker::DockerNotFound&) {
        // success: target state reached
    }
    co_return;
}

drogon::Task<bool> SidecarManager::isRunning(std::string_view sidecarId)
{
    try {
        auto inspect = co_await docker_.inspectContainer(sidecarId);
        co_return inspect.state.running && !inspect.state.paused;
    } catch (const acc::docker::DockerNotFound&) {
        co_return false;
    }
}

}  // namespace acc::lazytainer
