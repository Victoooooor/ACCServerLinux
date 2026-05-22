// SPDX-License-Identifier: MIT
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

// One source of truth for the label prefix. Every per-instance label is
// "lazytainer.group.<instanceId>.<knob>" — group as a noun in lazytainer's
// vocabulary maps to "instance" in ours.
std::string groupPrefix(std::string_view instanceId)
{
    std::string p;
    p.reserve(std::string_view{"lazytainer.group."}.size() + instanceId.size());
    p.append("lazytainer.group.");
    p.append(instanceId);
    return p;
}

// Render a chrono::seconds as a bare integer-second string. Lazytainer
// parses this with strconv.Atoi so a trailing "s" would be rejected.
std::string secondsAsString(std::chrono::seconds s)
{
    return std::to_string(s.count());
}

// "udp,tcp" — the order is fixed; lazytainer's parser is comma-split and
// position-agnostic, but we keep UDP first because that's the gameplay
// port and the one most likely to receive the wake-up packet.
std::string portsLabel(std::uint16_t udp, std::uint16_t tcp)
{
    std::string out;
    out.reserve(12);
    out.append(std::to_string(udp));
    out.push_back(',');
    out.append(std::to_string(tcp));
    return out;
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
    // Deterministic name keyed on the instance id — guarantees one sidecar
    // per instance and lets `docker ps --filter name=lazytainer-...` work
    // from the host without going through the controller.
    spec.name = "lazytainer-" + cfg.instanceId;

    // Environment:
    //   VERBOSE        — turn on lazytainer's detailed logging so the
    //                    controller's log-tail UI surfaces useful state.
    //   IPV6_DISABLED  — we don't allocate v6 ports for ACC instances,
    //                    so skip the v6 packet counters entirely.
    //   DOCKER_HOST    — route lazytainer's Docker SDK through the same
    //                    Tecnativa socket-proxy the controller uses, so a
    //                    sidecar compromise doesn't equal raw socket
    //                    access. lazytainer uses the standard Go Docker
    //                    SDK which respects DOCKER_HOST via client.FromEnv().
    //                    The socket-proxy MUST expose containers/pause +
    //                    containers/unpause (compose env: PAUSE=1) for
    //                    this to work; that's tracked in docker/compose.yml.
    //
    //                    Security tradeoff (chosen path = socket-proxy):
    //                      * pro: sidecar shares the controller's least-privilege
    //                        Docker surface — read containers + pause/unpause
    //                        only. A compromised lazytainer cannot exec into
    //                        a container, build images, or write the host fs.
    //                      * con: a network hop is added between sidecar and
    //                        daemon; if socket-proxy is down, sidecars lose
    //                        their ability to pause/unpause and effectively
    //                        no-op (lazytainer logs DSN errors but does not
    //                        crash).
    //                      * fallback (NOT used here): bind-mount
    //                        /var/run/docker.sock read-write into the
    //                        sidecar. Simpler, but a sidecar compromise
    //                        would equal root on the host — which is the
    //                        exact reason we run socket-proxy.
    //                    See docs/architecture.md "Docker Engine API access
    //                    pattern" for the matching argument used for the
    //                    controller itself.
    // Sidecar runs on `network: host` (needs to see host-iface packet
    // counters for wake-on-traffic), which means it CANNOT resolve the
    // compose-internal DNS name `docker-socket-proxy`. The proxy is
    // therefore also published on loopback (`127.0.0.1:2375` — see
    // docker/compose.yml ports stanza) and the sidecar reaches it via
    // that address.
    spec.env = {
        "VERBOSE=true",
        "IPV6_DISABLED=true",
        "DOCKER_HOST=tcp://127.0.0.1:2375",
        // LAZYTAINER_SELF_NAME bypasses the os.Hostname()-based self-
        // discovery that doesn't work under --network=host. Set to the
        // container's name we picked above so the patched lazytainer
        // can find itself in `docker containers list` output without
        // depending on the (incorrect) hostname. See sidecar.hpp's
        // imageRef comment + docs/known-issues.md.
        std::string{"LAZYTAINER_SELF_NAME="} + spec.name,
    };
    // Callback URLs: when set, lazytainer-fork POSTs to these instead of
    // hitting the Docker pause/unpause API. This keeps the controller's
    // DB authoritative (the loopback /api/internal/* handler updates
    // the row + then calls Docker). Empty -> fall back to upstream
    // direct-Docker behaviour. See config.hpp::SidecarConfig for the
    // wire-format and the loopback-only contract.
    if (!cfg.pauseCallbackUrl.empty()) {
        spec.env.emplace_back(
            std::string{"LAZYTAINER_PAUSE_CALLBACK_URL="} + cfg.pauseCallbackUrl);
    }
    if (!cfg.wakeCallbackUrl.empty()) {
        spec.env.emplace_back(
            std::string{"LAZYTAINER_WAKE_CALLBACK_URL="} + cfg.wakeCallbackUrl);
    }
    // Per-instance bearer the fork includes in X-Lazytainer-Token header
    // on every callback. The controller refuses callbacks whose header
    // doesn't match `instances.internal_token` for this id. Emitted only
    // when callback URLs are set — without a callback there's nothing
    // for the token to authorize.
    //
    // Security note (L1 — accepted, low severity):
    //   The token (256-bit, RAND_bytes) lives in two plaintext locations:
    //     1. This env var — visible via `docker inspect <sidecar-container>`.
    //     2. The `instances.internal_token` SQLite column.
    //   Anyone who can reach the Tecnativa socket-proxy and issue
    //   `GET /containers/<id>/json` (CONTAINERS=1 permits this) can read it.
    //   Exposure is contained by the C1 host-firewall rule that blocks the
    //   game uid (1000) from reaching the proxy on 127.0.0.1:2375 — the only
    //   local processes that can reach the proxy are the controller (bridge)
    //   and lazytainer sidecars (uid 0 / root), both of which already hold
    //   the token legitimately.  The token cannot be changed in-place; to
    //   rotate it, recreate the instance (UI: Delete → Create).
    //   Longer-term: a Docker-free lazytainer fork would let us remove the
    //   loopback proxy publish entirely, closing the inspect path at the root.
    //   See docs/audit-security-selfhosted.md "L1" for the full trade-off.
    if (!cfg.callbackToken.empty()) {
        spec.env.emplace_back(
            std::string{"LAZYTAINER_CALLBACK_TOKEN="} + cfg.callbackToken);
    }

    // ---- Labels ----
    // Lazytainer reads its OWN labels for per-group `lazytainer.group.
    // <id>.<knob>` config, then finds the PAUSE TARGETS by listing
    // containers whose `lazytainer.group` label matches the group name.
    //
    // CRITICAL: the sidecar itself MUST NOT carry the bare
    // `lazytainer.group=<instanceId>` label. If it does, lazytainer
    // includes the sidecar in the target list and pauses it first,
    // freezing itself before it can pause the actual ACC instance.
    // Observed: sidecar status=paused, ACC instance still running. The
    // ACC instance carries that label on its own (set by service.cpp);
    // that's the only place it belongs.
    //
    // Self-discovery for THIS container uses the LAZYTAINER_SELF_NAME
    // env var (handled by our lazytainer-fork patch) — see sidecar.hpp.
    const auto p = groupPrefix(cfg.instanceId);
    spec.labels = {
        {p + ".ports",                    portsLabel(cfg.udpPort, cfg.tcpPort)},
        {p + ".netInterface",             cfg.netInterface},
        {p + ".sleepMethod",              "pause"},
        {p + ".inactiveTimeout",          secondsAsString(cfg.inactiveTimeout)},
        {p + ".minPacketThreshold",       std::to_string(cfg.minPacketThreshold)},
        {p + ".pollRate",                 secondsAsString(cfg.pollRate)},
    };

    // ---- HostConfig ----
    // Lazytainer needs to read raw packet counters from the host's network
    // namespace — host networking is required for that. We harden the
    // privilege surface as aggressively as the runtime requirement allows:
    //
    //   capDrop=ALL  — discard every default Linux capability (CHOWN,
    //                  DAC_OVERRIDE, SETUID, KILL, NET_BIND_SERVICE, …).
    //                  The image's entrypoint is a statically-linked Go
    //                  binary; it does not need shell default caps.
    //
    //   capAdd=NET_RAW  — libpcap's BPF socket (SOCK_RAW) is the mechanism
    //                     lazytainer uses to count inbound packets per port.
    //                     NET_RAW is the minimum capability that enables
    //                     raw-packet sockets. NET_ADMIN is NOT added back;
    //                     it grants interface reconfiguration, routing table
    //                     writes, and ARP manipulation — none of which the
    //                     read-only packet counter needs. Dropping it means a
    //                     compromised sidecar cannot manipulate host routing
    //                     or inject ARP entries. (H4 finding in
    //                     docs/audit-security-selfhosted.md.)
    //
    //   securityOpt no-new-privileges  — blocks setuid/setgid binaries and
    //                     seccomp/AppArmor profile escalation. Prevents a
    //                     compromised sidecar from gaining additional
    //                     capabilities even if a setuid binary is somehow
    //                     introduced into the image layer.
    //
    //   user 65534:65534  — "nobody": a well-known unprivileged uid/gid
    //                     present on Alpine (the lazytainer base image).
    //                     The Go binary is statically linked and does not
    //                     need to write to the filesystem, so non-root is
    //                     safe. Running as uid 65534 keeps it distinct from
    //                     the ACC game container's uid 1000 (acc user),
    //                     which is important for the C1 iptables mitigation
    //                     that filters by uid-owner. (H4 + C1 in the audit.)
    spec.networkMode = "host";
    spec.capDrop     = {"ALL"};
    spec.capAdd      = {"NET_RAW"};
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

    // M5 hardening: lazytainer is stateless — it persists nothing to disk
    // and carries no mutable configuration on the rootfs. Lock the rootfs
    // read-only unconditionally. The only writable path the upstream Go
    // binary may need is /tmp (scratch for Go runtime + haproxy-style
    // temporary files, if any). A small tmpfs there is sufficient.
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
    // Best-effort stop with a 5-second grace — lazytainer's main loop
    // checks the signal channel every second so this is comfortably
    // generous. A missing container (404) is treated as success because
    // the caller's goal state ("gone") is already true.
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
