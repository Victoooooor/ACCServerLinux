// SPDX-License-Identifier: Apache-2.0
//
// Smoke + correctness tests for users_repo against a freshly-migrated DB.
//
// Each test gets its own tmpdir + Connection + Migrator so test order is
// irrelevant. We avoid the in-memory `:memory:` URI here because some of
// the assertions rely on the schema being persisted across reconnects in
// later test additions; tmpfile is the cheapest portable choice.

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/users_repo.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <random>
#include <string>

namespace fs = std::filesystem;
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
              / ("acc_users_test_" + std::to_string(rng()) + "_"
                 + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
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

// Helper to spin up a fully-migrated Connection in one statement so each
// TEST body can focus on the assertion rather than plumbing.
struct Fixture {
    TempDir    dir;
    Connection conn;
    Fixture()
        : conn{dir.path() / "test.db"}
    {
        Migrator m(conn, findMigrationsDir());
        m.applyAll();
    }
};

}  // namespace

TEST(UsersRepoTest, RoleEnumStringRoundTrip)
{
    EXPECT_EQ(acc::db::roleToString(Role::Admin),  "admin");
    EXPECT_EQ(acc::db::roleToString(Role::Mod),    "mod");
    EXPECT_EQ(acc::db::roleToString(Role::Viewer), "viewer");

    EXPECT_EQ(acc::db::roleFromString("admin"),  Role::Admin);
    EXPECT_EQ(acc::db::roleFromString("mod"),    Role::Mod);
    EXPECT_EQ(acc::db::roleFromString("viewer"), Role::Viewer);

    // Cast the [[nodiscard]] return to void; the call throws, so the value
    // never materialises, but the attribute fires without the cast.
    EXPECT_THROW((void)acc::db::roleFromString("root"), std::invalid_argument);
}

TEST(UsersRepoTest, InsertThenFindByUsernameRoundTrip)
{
    Fixture f;

    User u{};
    u.username     = "alice";
    u.passwordHash = "$2b$12$abcd";
    u.role         = Role::Admin;
    u.totpSecret   = std::string{"JBSWY3DPEHPK3PXP"};
    u.createdAt    = 1715000000;
    u.lastLogin    = std::nullopt;

    const auto id = acc::db::insertUser(f.conn, u);
    EXPECT_GT(id, 0);

    const auto fetched = acc::db::findUserByUsername(f.conn, "alice");
    ASSERT_TRUE(fetched.has_value());
    EXPECT_EQ(fetched->id,           id);
    EXPECT_EQ(fetched->username,     "alice");
    EXPECT_EQ(fetched->passwordHash, "$2b$12$abcd");
    EXPECT_EQ(fetched->role,         Role::Admin);
    ASSERT_TRUE(fetched->totpSecret.has_value());
    EXPECT_EQ(*fetched->totpSecret,  "JBSWY3DPEHPK3PXP");
    EXPECT_EQ(fetched->createdAt,    1715000000);
    EXPECT_FALSE(fetched->lastLogin.has_value());
}

TEST(UsersRepoTest, OptionalFieldsRoundTripAsNullAndValue)
{
    Fixture f;

    User u{};
    u.username     = "bob";
    u.passwordHash = "x";
    u.role         = Role::Viewer;
    u.createdAt    = 100;
    // leave totpSecret + lastLogin as nullopt

    const auto id = acc::db::insertUser(f.conn, u);
    auto fetched  = acc::db::findUserById(f.conn, id);
    ASSERT_TRUE(fetched.has_value());
    EXPECT_FALSE(fetched->totpSecret.has_value());
    EXPECT_FALSE(fetched->lastLogin.has_value());

    // updateLastLogin should fill the optional column.
    EXPECT_TRUE(acc::db::updateUserLastLogin(f.conn, id, 999));
    fetched = acc::db::findUserById(f.conn, id);
    ASSERT_TRUE(fetched.has_value());
    ASSERT_TRUE(fetched->lastLogin.has_value());
    EXPECT_EQ(*fetched->lastLogin, 999);
}

TEST(UsersRepoTest, UniqueUsernameConstraintRejectsDuplicate)
{
    Fixture f;

    User u{};
    u.username     = "carol";
    u.passwordHash = "h";
    u.role         = Role::Mod;
    u.createdAt    = 1;

    EXPECT_NO_THROW(acc::db::insertUser(f.conn, u));
    EXPECT_THROW(acc::db::insertUser(f.conn, u), acc::db::SqliteError);
}

TEST(UsersRepoTest, FindMissingReturnsNullopt)
{
    Fixture f;
    EXPECT_FALSE(acc::db::findUserById      (f.conn, 99999).has_value());
    EXPECT_FALSE(acc::db::findUserByUsername(f.conn, "nope").has_value());
}

TEST(UsersRepoTest, DeleteRemovesRow)
{
    Fixture f;
    User u{};
    u.username     = "dave";
    u.passwordHash = "h";
    u.role         = Role::Viewer;
    u.createdAt    = 1;
    const auto id = acc::db::insertUser(f.conn, u);

    EXPECT_TRUE(acc::db::deleteUser(f.conn, id));
    EXPECT_FALSE(acc::db::findUserById(f.conn, id).has_value());
    EXPECT_FALSE(acc::db::deleteUser(f.conn, id));   // second delete is a no-op
}
