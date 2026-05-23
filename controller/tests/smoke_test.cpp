// SPDX-License-Identifier: Apache-2.0
//
// Smoke tests + controller config tests.
// Proves the test harness, controller_core lib, and Drogon headers link,
// and verifies loadConfigFromEnv() parses the new Task 9 knobs correctly.

#include "api/health.hpp"
#include "config.hpp"

#include <drogon/HttpAppFramework.h>
#include <gtest/gtest.h>

#include <cstdlib>

TEST(SmokeTest, HealthHeaderIncludable)
{
    // If this TU compiles and links, the test harness is wired up.
    SUCCEED();
}

TEST(SmokeTest, DrogonAppSingletonReachable)
{
    // Drogon's app() must be callable — proves we link Drogon properly.
    auto& app = drogon::app();
    (void)app;
    SUCCEED();
}

TEST(SmokeTest, RegisterHealthRoutesIsCallable)
{
    // Don't actually run the server — just confirm the function pointer
    // resolves at link time.
    auto fn = &acc::api::registerHealthRoutes;
    ASSERT_NE(fn, nullptr);
}

// =========================================================================
// Task 9 — ControllerConfig: CONTROLLER_WAKE_PROXY_IMAGE +
//           CONTROLLER_INSTANCE_NETWORK env knobs
// =========================================================================

TEST(ControllerConfigTest, WakeProxyImageDefaultIsAccWakeProxy)
{
    // Unset env -> default "acc-wake-proxy:latest".
    ::unsetenv("CONTROLLER_WAKE_PROXY_IMAGE");
    auto cfg = acc::loadConfigFromEnv();
    EXPECT_EQ(cfg.wakeProxyImage, "acc-wake-proxy:latest");
}

TEST(ControllerConfigTest, WakeProxyImageParsedFromEnv)
{
    ::setenv("CONTROLLER_WAKE_PROXY_IMAGE",
             "ghcr.io/acme/wake-proxy:sha256-abc", 1);
    auto cfg = acc::loadConfigFromEnv();
    EXPECT_EQ(cfg.wakeProxyImage, "ghcr.io/acme/wake-proxy:sha256-abc");
    ::unsetenv("CONTROLLER_WAKE_PROXY_IMAGE");
}

TEST(ControllerConfigTest, WakeProxyImageTrimsWhitespace)
{
    ::setenv("CONTROLLER_WAKE_PROXY_IMAGE", "  acc-wake-proxy:pinned  ", 1);
    auto cfg = acc::loadConfigFromEnv();
    EXPECT_EQ(cfg.wakeProxyImage, "acc-wake-proxy:pinned");
    ::unsetenv("CONTROLLER_WAKE_PROXY_IMAGE");
}

TEST(ControllerConfigTest, InstanceNetworkDefaultIsAccInstances)
{
    // Unset env -> default "acc-instances".
    ::unsetenv("CONTROLLER_INSTANCE_NETWORK");
    auto cfg = acc::loadConfigFromEnv();
    EXPECT_EQ(cfg.instanceNetwork, "acc-instances");
}

TEST(ControllerConfigTest, InstanceNetworkParsedFromEnv)
{
    ::setenv("CONTROLLER_INSTANCE_NETWORK", "my-game-net", 1);
    auto cfg = acc::loadConfigFromEnv();
    EXPECT_EQ(cfg.instanceNetwork, "my-game-net");
    ::unsetenv("CONTROLLER_INSTANCE_NETWORK");
}

TEST(ControllerConfigTest, InstanceNetworkTrimsWhitespace)
{
    ::setenv("CONTROLLER_INSTANCE_NETWORK", "  acc-instances  ", 1);
    auto cfg = acc::loadConfigFromEnv();
    EXPECT_EQ(cfg.instanceNetwork, "acc-instances");
    ::unsetenv("CONTROLLER_INSTANCE_NETWORK");
}
