// SPDX-License-Identifier: Apache-2.0
//
// Apply the on-disk migrations against a tmpfile DB and assert:
//   * applyAll() returns the discovered count on first run
//   * applyAll() returns 0 on second run (idempotent)
//   * every expected table exists in sqlite_master afterwards
//   * schema_migrations row count == number of migration files
//   * a missing directory raises MigrationError, not a crash

#include "db/connection.hpp"
#include "db/migrations.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using acc::db::Connection;
using acc::db::MigrationError;
using acc::db::Migrator;

namespace {

// Tmpdir scope guard mirroring tests/instance/config_test.cpp's pattern.
class TempDir {
public:
    TempDir()
    {
        std::random_device rd;
        std::mt19937       rng(rd());
        path_ = fs::temp_directory_path()
              / ("acc_db_test_" + std::to_string(rng()) + "_"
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

// Locate the controller/migrations dir at runtime. We assume the test is
// run from the build directory (ctest default), which is a sibling of
// controller/. Walk upward from the binary's CWD until we find a sibling
// `migrations/` containing 0001_initial.sql.
fs::path findMigrationsDir()
{
    fs::path here = fs::current_path();
    for (int i = 0; i < 8; ++i) {
        const fs::path candidate = here / "migrations" / "0001_initial.sql";
        if (fs::exists(candidate)) {
            return here / "migrations";
        }
        if (!here.has_parent_path() || here.parent_path() == here) break;
        here = here.parent_path();
    }
    // Last resort: <repo>/controller/migrations relative to source dir.
    // CMake passes the source dir as a compile-time macro below.
#ifdef ACC_CONTROLLER_SOURCE_DIR
    return fs::path{ACC_CONTROLLER_SOURCE_DIR} / "migrations";
#else
    return fs::path{"migrations"};
#endif
}

// Sniff sqlite_master for a table by name. Returns true iff the table
// exists in the connection's main DB.
bool tableExists(Connection& c, std::string_view name)
{
    auto s = c.prepare(
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;");
    s.bindText(1, name);
    return s.step();
}

// Count rows in a single-column SELECT COUNT(*) query. Tiny helper to
// keep test assertions readable.
int64_t scalarInt(Connection& c, std::string_view sql)
{
    auto s = c.prepare(sql);
    EXPECT_TRUE(s.step());
    return s.columnInt(0);
}

}  // namespace

TEST(MigrationsTest, ApplyAllCreatesEveryTable)
{
    TempDir   td;
    const auto dbPath = td.path() / "test.db";

    Connection conn(dbPath);
    Migrator   m(conn, findMigrationsDir());

    // Discover first so we know how many migrations we *expect* to apply.
    const auto migrations = m.discover();
    ASSERT_FALSE(migrations.empty()) << "no migration files discovered";

    const int applied = m.applyAll();
    EXPECT_EQ(applied, static_cast<int>(migrations.size()));

    // All five auth/RBAC + instance tables must exist after 0001.
    EXPECT_TRUE(tableExists(conn, "schema_migrations"));
    EXPECT_TRUE(tableExists(conn, "users"));
    EXPECT_TRUE(tableExists(conn, "sessions"));
    EXPECT_TRUE(tableExists(conn, "audit_log"));
    EXPECT_TRUE(tableExists(conn, "login_attempts"));
    EXPECT_TRUE(tableExists(conn, "instances"));

    // schema_migrations should have exactly one row per file.
    EXPECT_EQ(scalarInt(conn, "SELECT COUNT(*) FROM schema_migrations;"),
              static_cast<int64_t>(migrations.size()));

    // currentVersion() should match the highest discovered version.
    int maxV = 0;
    for (const auto& mig : migrations) maxV = std::max(maxV, mig.version);
    EXPECT_EQ(m.currentVersion(), maxV);
}

TEST(MigrationsTest, ReapplyIsIdempotent)
{
    TempDir   td;
    const auto dbPath = td.path() / "test.db";

    Connection conn(dbPath);
    Migrator   m(conn, findMigrationsDir());

    const int first  = m.applyAll();
    const int second = m.applyAll();

    EXPECT_GT(first,  0);   // first run applied something
    EXPECT_EQ(second, 0);   // second run was a no-op
    // schema_migrations didn't grow on the second invocation.
    EXPECT_EQ(scalarInt(conn, "SELECT COUNT(*) FROM schema_migrations;"),
              first);
}

TEST(MigrationsTest, MissingDirectoryThrows)
{
    TempDir    td;
    Connection conn(td.path() / "test.db");
    Migrator   m(conn, td.path() / "does_not_exist");

    EXPECT_THROW(m.applyAll(), MigrationError);
}

TEST(MigrationsTest, EmptyDirectoryReturnsZero)
{
    TempDir td;
    // td.path() exists but contains no .sql files.
    Connection conn(td.path() / "test.db");
    Migrator   m(conn, td.path());

    EXPECT_EQ(m.applyAll(), 0);
}

TEST(MigrationsTest, UnparsableSqlFilenameThrows)
{
    TempDir td;

    // Drop a deliberately-malformed migration into the temp dir.
    {
        std::ofstream out(td.path() / "broken_no_prefix.sql");
        out << "-- this should never be applied\n";
    }

    Connection conn(td.path() / "test.db");
    Migrator   m(conn, td.path());

    EXPECT_THROW(m.applyAll(), MigrationError);
}

TEST(MigrationsTest, NonSqlFilesAreSkipped)
{
    TempDir td;

    // Real migration that should still apply.
    {
        std::ofstream out(td.path() / "0001_min.sql");
        out << "CREATE TABLE foo(id INTEGER PRIMARY KEY);";
    }
    // Backup / README files commonly co-located -- must NOT trigger error.
    {
        std::ofstream out(td.path() / "README.md");
        out << "anything";
    }
    {
        std::ofstream out(td.path() / "0001_min.sql.bak");
        out << "garbage";
    }

    Connection conn(td.path() / "test.db");
    Migrator   m(conn, td.path());
    EXPECT_EQ(m.applyAll(), 1);
    EXPECT_TRUE(tableExists(conn, "foo"));
}
