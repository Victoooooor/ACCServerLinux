// SPDX-License-Identifier: Apache-2.0
//
// Tests for acc::lazytainer::SidecarManager.
//
// What's testable without a live Docker daemon:
//   * buildSpec() — the label/cap/network/mount/env shape. This is the
//     core of the module: every per-instance knob in SidecarConfig must
//     land in the right label slot with the right stringification.
//
// What we intentionally don't exercise here:
//   * spawn / recreate / destroy / isRunning — these are coroutines over
//     acc::docker::Client. The Client is a concrete class without a
//     virtual seam, so mocking it cleanly would either require:
//       (a) extracting an interface + injection layer just for tests, or
//       (b) running drogon::app() on a worker thread + intercepting HTTP.
//     Both are heavier than the value they add — spawn() is a 3-line
//     wrapper over already-tested Client methods, and destroy() is the
//     same with a 404-swallow. Integration coverage for both will live
//     in the future docker-integration test suite (see tests/docker
//     TODOs). The interesting failure mode — wrong spec going to the
//     daemon — is fully covered by the buildSpec tests below.

#include "lazytainer/config.hpp"
#include "lazytainer/sidecar.hpp"

#include "docker/client.hpp"
#include "docker/types.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using namespace acc::lazytainer;

namespace {

// Convenience: build a Client we don't actually use. SidecarManager only
// stores the reference; buildSpec never touches it.
acc::docker::Client makeUnusedClient()
{
    acc::docker::Client::Config cfg;
    cfg.baseUrl = "http://docker-socket-proxy:2375";
    return acc::docker::Client{cfg, /*http=*/nullptr};
}

SidecarConfig makeBaseCfg()
{
    SidecarConfig c;
    c.instanceId        = "11111111-2222-3333-4444-555555555555";
    c.udpPort           = 9231;
    c.tcpPort           = 9232;
    c.targetContainerId = "deadbeefcafef00d";
    // leave the rest at struct defaults so each test can mutate one knob
    return c;
}

// Look up a label by exact key, returning "" if absent — saves boilerplate
// in every assertion.
std::string labelOrEmpty(const acc::docker::ContainerCreateSpec& s,
                         const std::string& key)
{
    auto it = s.labels.find(key);
    if (it == s.labels.end()) return {};
    return it->second;
}

}  // namespace

// =========================================================================
// Image + name
// =========================================================================

TEST(SidecarBuildSpecTest, ImageRefFlowsThrough)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "ghcr.io/vmorganp/lazytainer:pinned-sha256-abc"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(spec.image, "ghcr.io/vmorganp/lazytainer:pinned-sha256-abc");
}

TEST(SidecarBuildSpecTest, ContainerNameDerivesFromInstanceId)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    // Name is now wake-proxy-<id> (was lazytainer-<id>).
    EXPECT_EQ(spec.name, "wake-proxy-11111111-2222-3333-4444-555555555555");
}

TEST(SidecarBuildSpecTest, NameIsUniquePerInstance)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto a = makeBaseCfg();
    a.instanceId = "aaa";
    auto b = makeBaseCfg();
    b.instanceId = "bbb";

    EXPECT_NE(m.buildSpec(a).name, m.buildSpec(b).name);
}

// =========================================================================
// Labels — wake-proxy has minimal labels (no lazytainer.group.* semantics)
// =========================================================================

TEST(SidecarBuildSpecTest, SidecarHasNoLazytainerGroupLabels)
{
    // Wake-proxy has no lazytainer.group.* labels; the proxy controls
    // pause/wake via HTTP callbacks, not label-based Docker discovery.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(labelOrEmpty(spec, "lazytainer.group"), "")
        << "bare lazytainer.group label must not appear on wake-proxy";
    for (const auto& [k, v] : spec.labels) {
        (void)v;
        EXPECT_FALSE(k.rfind("lazytainer.group.", 0) == 0)
            << "no lazytainer.group.* labels on wake-proxy: " << k;
    }
}

TEST(SidecarBuildSpecTest, SidecarCarriesInstanceIdLabel)
{
    // acc.controller.instance_id allows docker ps / operator tooling to
    // find the proxy container the same way it finds the instance.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(labelOrEmpty(spec, "acc.controller.instance_id"),
              "11111111-2222-3333-4444-555555555555");
}

TEST(SidecarBuildSpecTest, EmitsExactlyOneLabel)
{
    // Wake-proxy only needs acc.controller.instance_id. Adding more labels
    // requires a new test to document and vet them.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(spec.labels.size(), 1u);
}

// =========================================================================
// Capabilities + network mode  (H4 security hardening)
// =========================================================================

TEST(SidecarBuildSpecTest, NetworkModeDefaultIsAccInstances)
{
    // With an unmodified SidecarConfig the proxy must join the default
    // "acc-instances" bridge so an out-of-the-box stack works without any
    // env-var tuning.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "acc-instances");
}

TEST(SidecarBuildSpecTest, NetworkModeFollowsCfgNetwork)
{
    // When an operator overrides CONTROLLER_INSTANCE_NETWORK the sidecar
    // MUST join the same bridge as the instance; a mismatch breaks Docker
    // DNS resolution (acc-instance-<id> is only visible on the shared bridge).
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.network = "my-game-net";

    auto spec = m.buildSpec(cfg);
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "my-game-net")
        << "sidecar must join the same bridge as its paired instance";
}

// H4: capDrop must contain "ALL" to discard every default Linux capability.
TEST(SidecarBuildSpecTest, CapDropAll)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_NE(std::find(spec.capDrop.begin(), spec.capDrop.end(), "ALL"),
              spec.capDrop.end())
        << "capDrop must contain ALL (H4: drop every default capability)";
}

// Wake-proxy binds ports >1024 via the host publish; it needs NO caps re-added.
// The old NET_RAW was required by lazytainer's libpcap — gone with the proxy.
TEST(SidecarBuildSpecTest, CapAddIsEmpty)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_TRUE(spec.capAdd.empty())
        << "wake-proxy needs no capabilities re-added (ports >1024, no raw sockets)";
}

// H4: no-new-privileges blocks setuid escalation and seccomp profile changes.
TEST(SidecarBuildSpecTest, SecurityOptNoNewPrivileges)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_NE(std::find(spec.securityOpt.begin(), spec.securityOpt.end(),
                        std::string{"no-new-privileges:true"}),
              spec.securityOpt.end())
        << "securityOpt must contain no-new-privileges:true (H4)";
}

// H4: sidecar must not run as root; uid 65534 (nobody) keeps it separate from
// the ACC game container's uid 1000, which is important for the C1 iptables
// mitigation that blocks the game uid from the Docker socket-proxy.
TEST(SidecarBuildSpecTest, UserIsNobodyNotRoot)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    ASSERT_TRUE(spec.user.has_value())
        << "spec.user must be set (H4: sidecar must not run as root)";
    // Must be non-root (not "0", "0:0", or empty which defaults to root).
    EXPECT_NE(*spec.user, "0");
    EXPECT_NE(*spec.user, "0:0");
    EXPECT_NE(*spec.user, "");
    // Positive assertion: explicitly the nobody uid/gid pair.
    EXPECT_EQ(*spec.user, "65534:65534")
        << "sidecar should run as nobody (65534:65534), distinct from game uid 1000";
}

// =========================================================================
// Restart policy + environment
// =========================================================================

TEST(SidecarBuildSpecTest, RestartPolicyUnlessStopped)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    ASSERT_TRUE(spec.restartPolicy.has_value());
    EXPECT_EQ(spec.restartPolicy->name, "unless-stopped");
}

TEST(SidecarBuildSpecTest, EnvHasNoLazytainerSpecificVars)
{
    // Wake-proxy replaces lazytainer entirely — VERBOSE, IPV6_DISABLED,
    // LAZYTAINER_SELF_NAME, and DOCKER_HOST must not appear.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    for (const auto& e : spec.env) {
        EXPECT_FALSE(e.rfind("VERBOSE=", 0) == 0)
            << "VERBOSE is a lazytainer knob; wake-proxy does not use it";
        EXPECT_FALSE(e.rfind("IPV6_DISABLED=", 0) == 0)
            << "IPV6_DISABLED is a lazytainer knob; wake-proxy does not use it";
        EXPECT_FALSE(e.rfind("LAZYTAINER_SELF_NAME=", 0) == 0)
            << "LAZYTAINER_SELF_NAME is a lazytainer patch; not needed by proxy";
        EXPECT_FALSE(e.rfind("DOCKER_HOST=", 0) == 0)
            << "DOCKER_HOST must be absent: wake-proxy needs no Docker access";
    }
}

TEST(SidecarBuildSpecTest, NoHostDockerSocketBindMount)
{
    // Wake-proxy has no Docker access — there must be NO docker.sock mount.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    for (const auto& mt : spec.mounts) {
        EXPECT_NE(mt.source, "/var/run/docker.sock");
        EXPECT_NE(mt.target, "/var/run/docker.sock");
    }
}

TEST(SidecarBuildSpecTest, CallbackTokenEnvEmittedWhenSet)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.pauseCallbackUrl = "http://127.0.0.1:8080/api/internal/instances/x/pause";
    cfg.wakeCallbackUrl  = "http://127.0.0.1:8080/api/internal/instances/x/wake";
    cfg.callbackToken    = "deadbeef";

    auto spec = m.buildSpec(cfg);
    EXPECT_NE(std::find(spec.env.begin(), spec.env.end(),
                        std::string{"LAZYTAINER_CALLBACK_TOKEN=deadbeef"}),
              spec.env.end());
}

TEST(SidecarBuildSpecTest, CallbackTokenEnvAbsentWhenUnset)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    // Default cfg has empty callbackToken — must NOT produce a token env var
    // (lazytainer-fork omits the header when env var is unset).
    auto spec = m.buildSpec(makeBaseCfg());
    for (const auto& e : spec.env) {
        EXPECT_FALSE(e.rfind("LAZYTAINER_CALLBACK_TOKEN=", 0) == 0)
            << "unexpected token env: " << e;
    }
}

// =========================================================================
// M5 hardening — ReadonlyRootfs + Tmpfs on the sidecar
// =========================================================================

TEST(SidecarBuildSpecTest, ReadonlyRootfsIsTrue)
{
    // Lazytainer is stateless: it persists nothing to disk. The rootfs must
    // be locked read-only unconditionally (no gate needed for the sidecar).
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    ASSERT_TRUE(spec.readonlyRootfs.has_value())
        << "readonlyRootfs must be set on the sidecar spec";
    EXPECT_TRUE(*spec.readonlyRootfs)
        << "readonlyRootfs must be true (sidecar is stateless)";
}

TEST(SidecarBuildSpecTest, TmpfsContainsTmpEntry)
{
    // A /tmp tmpfs is required so the Go runtime + any scratch writes don't
    // fail against the read-only rootfs.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_FALSE(spec.tmpfs.empty())
        << "sidecar spec must include at least one tmpfs entry";

    bool hasTmp = false;
    for (const auto& [path, opts] : spec.tmpfs) {
        if (path == "/tmp") {
            hasTmp = true;
            // Opts should declare a non-zero size and sticky bit.
            EXPECT_NE(opts.find("size="), std::string::npos)
                << "/tmp tmpfs must specify a size";
            EXPECT_NE(opts.find("1777"), std::string::npos)
                << "/tmp tmpfs must use mode=1777 (sticky world-writable)";
        }
    }
    EXPECT_TRUE(hasTmp) << "sidecar tmpfs list must include /tmp";
}

// Resource limits (H2 fix)
// =========================================================================

TEST(SidecarBuildSpecTest, DefaultLimitsApplied)
{
    // When constructed with default SidecarResourceLimits the buildSpec output
    // must carry memoryBytes, nanoCpus, and pidsLimit so the daemon enforces
    // the cap. Without these a single compromised sidecar could OOM the host.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};  // default limits

    auto spec = m.buildSpec(makeBaseCfg());

    ASSERT_TRUE(spec.memoryBytes.has_value());
    EXPECT_EQ(*spec.memoryBytes, 64LL * 1024 * 1024)
        << "default sidecar memory limit should be 64 MiB";

    ASSERT_TRUE(spec.nanoCpus.has_value());
    EXPECT_EQ(*spec.nanoCpus, 100'000'000LL)
        << "default sidecar CPU limit should be 0.1 CPU (100_000_000 ns/s)";

    ASSERT_TRUE(spec.pidsLimit.has_value());
    EXPECT_EQ(*spec.pidsLimit, 64LL)
        << "default sidecar PID limit should be 64";
}

TEST(SidecarBuildSpecTest, CustomLimitsFlowThrough)
{
    // Custom SidecarResourceLimits must flow into the spec unchanged.
    auto client = makeUnusedClient();
    SidecarResourceLimits limits;
    limits.memoryBytes = 128LL * 1024 * 1024;  // 128 MiB
    limits.nanoCpus    = 250'000'000LL;          // 0.25 CPU
    limits.pidsLimit   = 32LL;
    SidecarManager m{client, "img:test", limits};

    auto spec = m.buildSpec(makeBaseCfg());

    ASSERT_TRUE(spec.memoryBytes.has_value());
    EXPECT_EQ(*spec.memoryBytes, 128LL * 1024 * 1024);

    ASSERT_TRUE(spec.nanoCpus.has_value());
    EXPECT_EQ(*spec.nanoCpus, 250'000'000LL);

    ASSERT_TRUE(spec.pidsLimit.has_value());
    EXPECT_EQ(*spec.pidsLimit, 32LL);
}

TEST(SidecarBuildSpecTest, ZeroLimitsAreNotEmitted)
{
    // A zero value for any limit means "daemon default" (unlimited). The spec
    // should carry std::nullopt for those fields so the daemon key is absent
    // from the JSON body (matches Docker's "absent == keep default" semantics).
    auto client = makeUnusedClient();
    SidecarResourceLimits limits;
    limits.memoryBytes = 0;
    limits.nanoCpus    = 0;
    limits.pidsLimit   = 0;
    SidecarManager m{client, "img:test", limits};

    auto spec = m.buildSpec(makeBaseCfg());

    EXPECT_FALSE(spec.memoryBytes.has_value())
        << "zero memoryBytes should be omitted from spec";
    EXPECT_FALSE(spec.nanoCpus.has_value())
        << "zero nanoCpus should be omitted from spec";
    EXPECT_FALSE(spec.pidsLimit.has_value())
        << "zero pidsLimit should be omitted from spec";
}

// =========================================================================
// Task 8 — wake-proxy sidecar (replaces lazytainer)
// =========================================================================
//
// The sidecar is now the UDP/TCP wake-proxy, not lazytainer. It runs on
// the acc-instances bridge, publishes the host ports (proxy owns them),
// needs NO Docker access, and receives wake/pause callbacks via the
// existing LAZYTAINER_* env names (reused to avoid controller churn).

TEST(SidecarBuildSpecTest, IsWakeProxyNotLazytainer)
{
    // Sidecar spec must be the wake-proxy shape:
    //   * networkMode = acc-instances (bridge)
    //   * portBindings present (proxy owns host publish)
    //   * PROXY_UPSTREAM_HOST=acc-instance-<id> in env
    //   * NO DOCKER_HOST env (proxy needs no Docker access)
    auto client = makeUnusedClient();
    SidecarManager m{client, "acc-wake-proxy:latest"};
    auto cfg = makeBaseCfg();
    cfg.pauseCallbackUrl = "http://127.0.0.1:8080/api/internal/instances/x/pause";
    cfg.wakeCallbackUrl  = "http://127.0.0.1:8080/api/internal/instances/x/wake";
    cfg.callbackToken    = "tok123";

    auto spec = m.buildSpec(cfg);

    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "acc-instances")
        << "wake-proxy must join the acc-instances bridge";

    // Proxy owns host publish — portBindings must be non-empty.
    EXPECT_FALSE(spec.portBindings.empty())
        << "wake-proxy must publish the host ports (not the instance)";

    bool hasUpstream = false, hasDockerHost = false;
    for (const auto& e : spec.env) {
        if (e == "PROXY_UPSTREAM_HOST=acc-instance-11111111-2222-3333-4444-555555555555")
            hasUpstream = true;
        if (e.rfind("DOCKER_HOST=", 0) == 0)
            hasDockerHost = true;
    }
    EXPECT_TRUE(hasUpstream)
        << "env must carry PROXY_UPSTREAM_HOST=acc-instance-<full instanceId>";
    EXPECT_FALSE(hasDockerHost)
        << "wake-proxy needs NO Docker access — DOCKER_HOST must be absent";
}

TEST(SidecarBuildSpecTest, WakeProxyContainerNameIsCorrect)
{
    // Container name changes to wake-proxy-<id> so docker ps and the
    // controller's destroy() can find it without lazytainer-* prefix.
    auto client = makeUnusedClient();
    SidecarManager m{client, "acc-wake-proxy:latest"};
    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(spec.name,
              "wake-proxy-11111111-2222-3333-4444-555555555555");
}

TEST(SidecarBuildSpecTest, WakeProxyPublishesUdpAndTcpPorts)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "acc-wake-proxy:latest"};
    auto cfg = makeBaseCfg();
    cfg.udpPort = 9233;
    cfg.tcpPort = 9234;
    auto spec = m.buildSpec(cfg);

    // Both ports must appear in portBindings (host publish).
    acc::docker::ContainerPort udpKey{9233, "udp"};
    acc::docker::ContainerPort tcpKey{9234, "tcp"};
    auto udpIt = spec.portBindings.find(udpKey);
    auto tcpIt = spec.portBindings.find(tcpKey);
    ASSERT_NE(udpIt, spec.portBindings.end())
        << "wake-proxy must publish UDP game port on host";
    ASSERT_NE(tcpIt, spec.portBindings.end())
        << "wake-proxy must publish TCP game port on host";

    // Binding values: host port must match and hostIp must be empty
    // (bind on all interfaces — 0.0.0.0).
    ASSERT_FALSE(udpIt->second.empty()) << "UDP binding list must not be empty";
    EXPECT_EQ(udpIt->second[0].hostPort, "9233")
        << "UDP binding hostPort must equal the configured udpPort";
    EXPECT_EQ(udpIt->second[0].hostIp, "")
        << "UDP binding hostIp must be empty (bind on all interfaces)";

    ASSERT_FALSE(tcpIt->second.empty()) << "TCP binding list must not be empty";
    EXPECT_EQ(tcpIt->second[0].hostPort, "9234")
        << "TCP binding hostPort must equal the configured tcpPort";
    EXPECT_EQ(tcpIt->second[0].hostIp, "")
        << "TCP binding hostIp must be empty (bind on all interfaces)";
}

TEST(SidecarBuildSpecTest, WakeProxyEnvCarriesProxyKnobs)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "acc-wake-proxy:latest"};
    auto cfg = makeBaseCfg();
    cfg.udpPort = 9231;
    cfg.tcpPort = 9232;
    cfg.inactiveTimeout = std::chrono::seconds{600};
    cfg.pauseCallbackUrl = "http://127.0.0.1:8080/api/internal/instances/x/pause";
    cfg.wakeCallbackUrl  = "http://127.0.0.1:8080/api/internal/instances/x/wake";
    cfg.callbackToken    = "tok-abc";
    auto spec = m.buildSpec(cfg);

    // Check for all expected proxy env vars.
    auto hasEnv = [&](std::string_view expected) -> bool {
        for (const auto& e : spec.env) {
            if (e == expected) return true;
        }
        return false;
    };
    auto envStartsWith = [&](std::string_view prefix) -> bool {
        for (const auto& e : spec.env) {
            if (e.rfind(std::string{prefix}, 0) == 0) return true;
        }
        return false;
    };

    EXPECT_TRUE(hasEnv("PROXY_LISTEN_UDP=9231"))
        << "env must carry PROXY_LISTEN_UDP";
    EXPECT_TRUE(hasEnv("PROXY_LISTEN_TCP=9232"))
        << "env must carry PROXY_LISTEN_TCP";
    EXPECT_TRUE(hasEnv("PROXY_UPSTREAM_UDP=9231"))
        << "env must carry PROXY_UPSTREAM_UDP";
    EXPECT_TRUE(hasEnv("PROXY_UPSTREAM_TCP=9232"))
        << "env must carry PROXY_UPSTREAM_TCP";
    EXPECT_TRUE(hasEnv("PROXY_IDLE_TIMEOUT=600"))
        << "env must carry PROXY_IDLE_TIMEOUT in seconds";
    EXPECT_TRUE(hasEnv("PROXY_UPSTREAM_HOST=acc-instance-11111111-2222-3333-4444-555555555555"))
        << "env must carry PROXY_UPSTREAM_HOST=acc-instance-<full instanceId>";
    // Existing callback env reused (controller already emits them).
    EXPECT_TRUE(envStartsWith("LAZYTAINER_PAUSE_CALLBACK_URL="))
        << "env must carry LAZYTAINER_PAUSE_CALLBACK_URL";
    EXPECT_TRUE(envStartsWith("LAZYTAINER_WAKE_CALLBACK_URL="))
        << "env must carry LAZYTAINER_WAKE_CALLBACK_URL";
    EXPECT_TRUE(hasEnv("LAZYTAINER_CALLBACK_TOKEN=tok-abc"))
        << "env must carry LAZYTAINER_CALLBACK_TOKEN";
}

TEST(SidecarBuildSpecTest, WakeProxyHasNoLazytainerGroupLabels)
{
    // Wake-proxy has no lazytainer.group.* labels (no lazytainer semantic).
    // acc.controller.instance_id is the only label needed for ops visibility.
    auto client = makeUnusedClient();
    SidecarManager m{client, "acc-wake-proxy:latest"};
    auto spec = m.buildSpec(makeBaseCfg());

    for (const auto& [k, v] : spec.labels) {
        (void)v;
        EXPECT_FALSE(k.rfind("lazytainer.group.", 0) == 0)
            << "unexpected lazytainer label on wake-proxy: " << k;
    }
}

TEST(SidecarBuildSpecTest, WakeProxyHasNoCapAdd)
{
    // Wake-proxy binds ports >1024 — it needs NO special capabilities.
    // capDrop ALL + no capAdd is correct and sufficient.
    auto client = makeUnusedClient();
    SidecarManager m{client, "acc-wake-proxy:latest"};
    auto spec = m.buildSpec(makeBaseCfg());

    EXPECT_TRUE(spec.capAdd.empty())
        << "wake-proxy needs no capabilities re-added (ports >1024)";
    EXPECT_NE(std::find(spec.capDrop.begin(), spec.capDrop.end(), "ALL"),
              spec.capDrop.end())
        << "capDrop must still contain ALL";
}
