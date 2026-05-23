// SPDX-License-Identifier: Apache-2.0
//
// Tests for auth::LoginRateLimiter.

#include "auth/rate_limit.hpp"
#include "auth/session.hpp"   // ClockFn

#include "db/connection.hpp"
#include "db/migrations.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <random>
#include <string>

namespace fs = std::filesystem;
using acc::auth::LoginRateLimiter;
using acc::db::Connection;
using acc::db::Migrator;

namespace {

class TempDir {
public:
    TempDir()
    {
        std::random_device rd;
        std::mt19937       rng(rd());
        path_ = fs::temp_directory_path()
              / ("acc_auth_rl_" + std::to_string(rng()) + "_"
                 + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path_, ec); }
    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

fs::path findMigrationsDir()
{
    fs::path here = fs::current_path();
    for (int i = 0; i < 8; ++i) {
        if (fs::exists(here / "migrations" / "0001_initial.sql")) {
            return here / "migrations";
        }
        if (!here.has_parent_path() || here.parent_path() == here) break;
        here = here.parent_path();
    }
#ifdef ACC_CONTROLLER_SOURCE_DIR
    return fs::path{ACC_CONTROLLER_SOURCE_DIR} / "migrations";
#else
    return fs::path{"migrations"};
#endif
}

struct TickClock {
    std::shared_ptr<int64_t> now;
    TickClock() : now{std::make_shared<int64_t>(1'700'000'000)} {}
    acc::auth::ClockFn fn() const { auto n = now; return [n]{ return *n; }; }
    void set(int64_t v) { *now = v; }
    void advance(int64_t s) { *now += s; }
};

struct Fixture {
    TempDir    dir;
    Connection conn;
    TickClock  clock;
    Fixture() : conn{dir.path() / "test.db"}
    {
        Migrator m(conn, findMigrationsDir());
        m.applyAll();
    }
};

}  // namespace

TEST(LoginRateLimiterTest, AllowsInitialAttemptFromAnyIp)
{
    Fixture f;
    LoginRateLimiter rl{f.conn, {}, f.clock.fn()};
    EXPECT_TRUE(rl.allow("198.51.100.7"));
}

TEST(LoginRateLimiterTest, FiveFailuresInWindowBlockSixth)
{
    Fixture f;
    LoginRateLimiter::Config cfg{};
    cfg.maxFailures = 5;
    cfg.window      = std::chrono::seconds{300};
    LoginRateLimiter rl{f.conn, cfg, f.clock.fn()};

    const std::string ip = "203.0.113.42";
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(rl.allow(ip)) << "blocked too early at i=" << i;
        rl.recordAttempt(ip, /*success=*/false);
    }
    // 6th attempt should be denied — 5 failures already on record.
    EXPECT_FALSE(rl.allow(ip));
    EXPECT_EQ(rl.currentFailures(ip), 5);
}

TEST(LoginRateLimiterTest, SuccessesDontCountTowardLockout)
{
    Fixture f;
    LoginRateLimiter::Config cfg{};
    cfg.maxFailures = 3;
    LoginRateLimiter rl{f.conn, cfg, f.clock.fn()};

    const std::string ip = "192.0.2.1";
    for (int i = 0; i < 10; ++i) {
        rl.recordAttempt(ip, /*success=*/true);
    }
    EXPECT_TRUE(rl.allow(ip));
    EXPECT_EQ(rl.currentFailures(ip), 0);
}

TEST(LoginRateLimiterTest, MixedSuccessAndFailureCountsOnlyFailures)
{
    Fixture f;
    LoginRateLimiter::Config cfg{};
    cfg.maxFailures = 3;
    LoginRateLimiter rl{f.conn, cfg, f.clock.fn()};

    const std::string ip = "192.0.2.50";
    rl.recordAttempt(ip, false);
    rl.recordAttempt(ip, true);
    rl.recordAttempt(ip, false);
    rl.recordAttempt(ip, true);
    rl.recordAttempt(ip, false);
    EXPECT_EQ(rl.currentFailures(ip), 3);
    EXPECT_FALSE(rl.allow(ip));   // 3 failures, at the cap
}

TEST(LoginRateLimiterTest, WindowExpiryAllowsAgain)
{
    Fixture f;
    LoginRateLimiter::Config cfg{};
    cfg.maxFailures = 2;
    cfg.window      = std::chrono::seconds{60};
    LoginRateLimiter rl{f.conn, cfg, f.clock.fn()};

    const std::string ip = "192.0.2.99";
    rl.recordAttempt(ip, false);
    rl.recordAttempt(ip, false);
    EXPECT_FALSE(rl.allow(ip));

    // Advance past the window — old failures fall out of the count.
    f.clock.advance(61);
    EXPECT_EQ(rl.currentFailures(ip), 0);
    EXPECT_TRUE(rl.allow(ip));
}

TEST(LoginRateLimiterTest, DifferentIpsAreIndependent)
{
    Fixture f;
    LoginRateLimiter::Config cfg{};
    cfg.maxFailures = 2;
    LoginRateLimiter rl{f.conn, cfg, f.clock.fn()};

    rl.recordAttempt("10.0.0.1", false);
    rl.recordAttempt("10.0.0.1", false);
    EXPECT_FALSE(rl.allow("10.0.0.1"));
    // Sibling IP is unaffected.
    EXPECT_TRUE (rl.allow("10.0.0.2"));
    EXPECT_EQ(rl.currentFailures("10.0.0.2"), 0);
}

TEST(LoginRateLimiterTest, EmptyIpIsAlwaysAllowed_AvoidsDroppingLocalhost)
{
    Fixture f;
    LoginRateLimiter rl{f.conn, {}, f.clock.fn()};
    // Pour failures against the empty key — allow() must still return true.
    for (int i = 0; i < 100; ++i) rl.recordAttempt("", false);
    EXPECT_TRUE(rl.allow(""));
}

TEST(LoginRateLimiterTest, ZeroMaxFailuresDisablesLimiting)
{
    Fixture f;
    LoginRateLimiter::Config cfg{};
    cfg.maxFailures = 0;
    LoginRateLimiter rl{f.conn, cfg, f.clock.fn()};

    for (int i = 0; i < 100; ++i) rl.recordAttempt("10.0.0.1", false);
    EXPECT_TRUE(rl.allow("10.0.0.1"));
}
