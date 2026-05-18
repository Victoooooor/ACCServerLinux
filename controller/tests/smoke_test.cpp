// SPDX-License-Identifier: MIT
//
// Trivial smoke test — proves the test harness, controller_core lib, and
// Drogon headers all link together. Real tests land in follow-up tasks.

#include "api/health.hpp"

#include <drogon/HttpAppFramework.h>
#include <gtest/gtest.h>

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
