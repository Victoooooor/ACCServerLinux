// SPDX-License-Identifier: Apache-2.0
//
// Tests for auth::generateSessionId and auth::SessionManager.
//
// SessionManager is driven against a real (file-backed) sqlite DB so the
// repo round-trip is exercised end-to-end. A controllable clock lets us
// step time forward for expiry / sweep tests without sleeping.

#include "auth/session.hpp"

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/users_repo.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <unordered_set>

namespace fs = std::filesystem;
using acc::auth::generateSessionId;
using acc::auth::SessionManager;
using acc::db::Connection;
using acc::db::Migrator;
using acc::db::Role;
using acc::db::User;

namespace {

class TempDir {
public:
    TempDir()
    {
        std::random_device rd;
        std::mt19937       rng(rd());
        path_ = fs::temp_directory_path()
              / ("acc_auth_session_" + std::to_string(rng()) + "_"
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

// Mutable-time clock injected into SessionManager. Lets each test rewind/
// fast-forward by reassigning `*now` outside the lambda.
struct TickClock {
    std::shared_ptr<int64_t> now;
    TickClock() : now{std::make_shared<int64_t>(1'000'000'000)} {}
    acc::auth::ClockFn fn() const { auto n = now; return [n]{ return *n; }; }
    void set(int64_t v) { *now = v; }
    void advance(int64_t s) { *now += s; }
};

struct Fixture {
    TempDir    dir;
    Connection conn;
    TickClock  clock;
    int64_t    aliceId{0};

    Fixture() : conn{dir.path() / "test.db"}
    {
        Migrator m(conn, findMigrationsDir());
        m.applyAll();
        User u{};
        u.username     = "alice";
        u.passwordHash = "$2b$10$abcdefghijklmnopqrstuvabcdefghij";
        u.role         = Role::Viewer;
        u.createdAt    = 1;
        aliceId = acc::db::insertUser(conn, u);
    }
};

}  // namespace

TEST(SessionIdTest, ReturnsSixtyFourHexChars)
{
    const std::string id = generateSessionId();
    EXPECT_EQ(id.size(), 64u);
    for (char c : id) {
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        EXPECT_TRUE(isHex) << "non-hex char '" << c << "' in id=" << id;
    }
}

TEST(SessionIdTest, TenThousandIdsAreUnique)
{
    std::unordered_set<std::string> seen;
    seen.reserve(10'000);
    for (int i = 0; i < 10'000; ++i) {
        auto id = generateSessionId();
        auto [_, inserted] = seen.insert(id);
        ASSERT_TRUE(inserted) << "collision at i=" << i;
    }
}

TEST(SessionManagerTest, CreateAndValidateRoundTrip)
{
    Fixture f;
    SessionManager sm{f.conn, f.clock.fn()};

    const auto s = sm.create(f.aliceId,
                             std::string{"unit-test/1.0"},
                             std::string{"127.0.0.1"});
    EXPECT_EQ(s.userId, f.aliceId);
    EXPECT_GT(s.expiresAt, s.createdAt);

    auto u = sm.validate(s.id);
    ASSERT_TRUE(u.has_value());
    EXPECT_EQ(u->id, f.aliceId);
    EXPECT_EQ(u->username, "alice");
}

TEST(SessionManagerTest, ValidateRejectsExpired)
{
    Fixture f;
    SessionManager sm{f.conn, f.clock.fn()};

    const auto s = sm.create(f.aliceId, std::nullopt, std::nullopt,
                             std::chrono::seconds{10});
    // Step past expiry — same TickClock used by SessionManager.
    f.clock.advance(11);
    EXPECT_FALSE(sm.validate(s.id).has_value());
}

TEST(SessionManagerTest, ValidateRejectsRevoked)
{
    Fixture f;
    SessionManager sm{f.conn, f.clock.fn()};
    const auto s = sm.create(f.aliceId, std::nullopt, std::nullopt);
    EXPECT_TRUE(sm.validate(s.id).has_value());
    sm.revoke(s.id);
    EXPECT_FALSE(sm.validate(s.id).has_value());
}

TEST(SessionManagerTest, ValidateRejectsUnknownAndEmpty)
{
    Fixture f;
    SessionManager sm{f.conn, f.clock.fn()};
    EXPECT_FALSE(sm.validate("").has_value());
    EXPECT_FALSE(sm.validate("0000000000000000000000000000000000000000000000000000000000000000").has_value());
}

TEST(SessionManagerTest, RevokeAllForUserDropsEveryUserSession)
{
    Fixture f;
    SessionManager sm{f.conn, f.clock.fn()};

    auto s1 = sm.create(f.aliceId, std::nullopt, std::nullopt);
    auto s2 = sm.create(f.aliceId, std::nullopt, std::nullopt);
    auto s3 = sm.create(f.aliceId, std::nullopt, std::nullopt);
    EXPECT_TRUE(sm.validate(s1.id).has_value());
    EXPECT_TRUE(sm.validate(s2.id).has_value());
    EXPECT_TRUE(sm.validate(s3.id).has_value());

    const int removed = sm.revokeAllForUser(f.aliceId);
    EXPECT_EQ(removed, 3);
    EXPECT_FALSE(sm.validate(s1.id).has_value());
    EXPECT_FALSE(sm.validate(s2.id).has_value());
    EXPECT_FALSE(sm.validate(s3.id).has_value());
}

TEST(SessionManagerTest, SweepExpiredRemovesOnlyExpiredRows)
{
    Fixture f;
    SessionManager sm{f.conn, f.clock.fn()};

    // s1 expires soon, s2 is long-lived.
    const auto s1 = sm.create(f.aliceId, std::nullopt, std::nullopt,
                              std::chrono::seconds{5});
    const auto s2 = sm.create(f.aliceId, std::nullopt, std::nullopt,
                              std::chrono::hours{24});

    // Step past s1's expiry, but well before s2's.
    f.clock.advance(10);

    const int removed = sm.sweepExpired();
    EXPECT_EQ(removed, 1);
    EXPECT_FALSE(sm.validate(s1.id).has_value());
    EXPECT_TRUE (sm.validate(s2.id).has_value());
}

TEST(SessionManagerTest, ValidateReturnsNulloptWhenUserDeleted)
{
    Fixture f;
    SessionManager sm{f.conn, f.clock.fn()};
    const auto s = sm.create(f.aliceId, std::nullopt, std::nullopt);
    EXPECT_TRUE(sm.validate(s.id).has_value());

    // CASCADE on the FK should also delete the session row, but the
    // contract is "validate returns nullopt" regardless.
    EXPECT_TRUE(acc::db::deleteUser(f.conn, f.aliceId));
    EXPECT_FALSE(sm.validate(s.id).has_value());
}
