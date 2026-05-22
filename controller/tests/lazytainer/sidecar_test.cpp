// SPDX-License-Identifier: MIT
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
    EXPECT_EQ(spec.name, "lazytainer-11111111-2222-3333-4444-555555555555");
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
// Labels — the heart of the integration with lazytainer
// =========================================================================

TEST(SidecarBuildSpecTest, SidecarOmitsBareGroupLabel)
{
    // CRITICAL: the bare `lazytainer.group=<id>` label must NEVER appear
    // on the sidecar container itself — only on the target ACC instance.
    // If the sidecar carried it too, lazytainer's getContainers() filter
    // would return both, and the pause loop would freeze the sidecar
    // FIRST (iterates in arbitrary order), leaving the ACC instance
    // running while the sidecar can no longer wake it.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(labelOrEmpty(spec, "lazytainer.group"), "");
}

TEST(SidecarBuildSpecTest, PortsLabelEncodesUdpThenTcp)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.udpPort = 9233;
    cfg.tcpPort = 9234;
    auto spec = m.buildSpec(cfg);

    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.ports"),
              "9233,9234");
}

TEST(SidecarBuildSpecTest, PortsLabelHandlesEdgePortNumbers)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.udpPort = 1;
    cfg.tcpPort = 65535;
    auto spec = m.buildSpec(cfg);

    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.ports"),
              "1,65535");
}

TEST(SidecarBuildSpecTest, SleepMethodIsPause)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.sleepMethod"),
              "pause");
}

TEST(SidecarBuildSpecTest, NetInterfaceDefault)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.netInterface"),
              "eth0");
}

TEST(SidecarBuildSpecTest, NetInterfaceCustom)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.netInterface = "ens5";
    auto spec = m.buildSpec(cfg);
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.netInterface"),
              "ens5");
}

TEST(SidecarBuildSpecTest, InactiveTimeoutDefault1800Seconds)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    // 30 minutes -> 1800 seconds, bare integer.
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.inactiveTimeout"),
              "1800");
}

TEST(SidecarBuildSpecTest, InactiveTimeoutCustomFlowsThroughAsSeconds)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.inactiveTimeout = std::chrono::seconds{42};
    auto spec = m.buildSpec(cfg);
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.inactiveTimeout"),
              "42");
}

TEST(SidecarBuildSpecTest, InactiveTimeoutAcceptsHours)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.inactiveTimeout = std::chrono::hours{2};
    auto spec = m.buildSpec(cfg);
    // chrono::hours{2} -> 7200 seconds. Critical: no "h" suffix, no
    // millisecond unit.
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.inactiveTimeout"),
              "7200");
}

TEST(SidecarBuildSpecTest, MinPacketThresholdDefault5)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.minPacketThreshold"),
              "5");
}

TEST(SidecarBuildSpecTest, MinPacketThresholdCustomFlowsThrough)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.minPacketThreshold = 250;
    auto spec = m.buildSpec(cfg);
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.minPacketThreshold"),
              "250");
}

TEST(SidecarBuildSpecTest, PollRateDefault5Seconds)
{
    // Default lowered from upstream's 60s to 5s so a driver's first
    // connect attempt lands inside ACC's ~10-15s client timeout. See
    // SidecarConfig::pollRate comment for the rationale.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.pollRate"),
              "5");
}

TEST(SidecarBuildSpecTest, PollRateCustomFlowsThroughAsSeconds)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.pollRate = std::chrono::seconds{15};
    auto spec = m.buildSpec(cfg);
    EXPECT_EQ(labelOrEmpty(
                  spec,
                  "lazytainer.group.11111111-2222-3333-4444-555555555555.pollRate"),
              "15");
}

TEST(SidecarBuildSpecTest, EmitsExactlySixLabels)
{
    // Defensive: if someone adds a label they MUST add a test for it
    // above. Number bump in this assertion forces the conversation.
    //
    // Six (was seven): the bare `lazytainer.group=<id>` label was
    // removed because lazytainer's getContainers() would otherwise
    // include the sidecar in its own pause-target list. See
    // SidecarBuildSpecTest::SidecarOmitsBareGroupLabel.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_EQ(spec.labels.size(), 6u);
}

TEST(SidecarBuildSpecTest, AllPerInstanceLabelsScopedByInstanceId)
{
    // The per-knob labels must include the instance id in their key.
    // Without that, two sidecars on the same host would clobber each
    // other's settings inside lazytainer's group map.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto cfg = makeBaseCfg();
    cfg.instanceId = "abc-instance";
    auto spec = m.buildSpec(cfg);

    int scoped = 0;
    for (const auto& [k, v] : spec.labels) {
        (void)v;
        if (k.rfind("lazytainer.group.abc-instance.", 0) == 0) ++scoped;
    }
    // 6 per-knob labels (ports, netInterface, sleepMethod,
    // inactiveTimeout, minPacketThreshold, pollRate) — the 7th is the
    // un-scoped "lazytainer.group" tag.
    EXPECT_EQ(scoped, 6);
}

// =========================================================================
// Capabilities + network mode  (H4 security hardening)
// =========================================================================

TEST(SidecarBuildSpecTest, NetworkModeIsHost)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "host");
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

// H4: only NET_RAW should be re-added; NET_ADMIN must NOT appear.
// libpcap needs NET_RAW for BPF sockets; NET_ADMIN (interface reconfiguration,
// routing-table writes, ARP injection) is not needed for read-only counting.
TEST(SidecarBuildSpecTest, CapAddOnlyNetRaw)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());

    // NET_RAW must be present — required by libpcap.
    EXPECT_NE(std::find(spec.capAdd.begin(), spec.capAdd.end(), "NET_RAW"),
              spec.capAdd.end())
        << "capAdd must include NET_RAW for libpcap packet counting";

    // NET_ADMIN must NOT be present — unnecessary and grants dangerous host-net
    // mutation capabilities (routing, ARP).
    EXPECT_EQ(std::find(spec.capAdd.begin(), spec.capAdd.end(), "NET_ADMIN"),
              spec.capAdd.end())
        << "capAdd must NOT include NET_ADMIN (H4: read-only pcap does not need it)";

    // Exactly one capability should be re-added.
    EXPECT_EQ(spec.capAdd.size(), 1u)
        << "capAdd should contain exactly NET_RAW and nothing else";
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

TEST(SidecarBuildSpecTest, EnvCarriesVerboseAndIpv6Disabled)
{
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    EXPECT_NE(std::find(spec.env.begin(), spec.env.end(), std::string{"VERBOSE=true"}),
              spec.env.end());
    EXPECT_NE(std::find(spec.env.begin(), spec.env.end(),
                        std::string{"IPV6_DISABLED=true"}),
              spec.env.end());
}

TEST(SidecarBuildSpecTest, EnvRoutesDockerHostThroughSocketProxy)
{
    // Security-critical: must NOT bind /var/run/docker.sock directly. The
    // sidecar should talk to the socket-proxy the same way the controller
    // does. If a future refactor accidentally swaps this for a host bind
    // mount, this test plus the absence-of-mount test below will fail.
    auto client = makeUnusedClient();
    SidecarManager m{client, "img:test"};

    auto spec = m.buildSpec(makeBaseCfg());
    // Sidecar runs on `network: host` and CANNOT resolve compose's
    // internal DNS name `docker-socket-proxy`; it reaches the proxy
    // through the loopback-published port instead. See sidecar.cpp
    // for the matching rationale.
    EXPECT_NE(std::find(spec.env.begin(), spec.env.end(),
                        std::string{"DOCKER_HOST=tcp://127.0.0.1:2375"}),
              spec.env.end());
}

TEST(SidecarBuildSpecTest, NoHostDockerSocketBindMount)
{
    // Sister assertion to the DOCKER_HOST test: there should be NO mount
    // exposing /var/run/docker.sock into the sidecar. Mounts are the path
    // a regression would take to give lazytainer raw socket access.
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
