// SPDX-License-Identifier: Apache-2.0
//
// ConnectionPool tests — verify the basic acquire/return cycle, that the
// pool reuses connections up to its cap, and that the deleter is safe when
// the pool has been destroyed before the connection returns.

#include "db/connection.hpp"
#include "db/pool.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

fs::path makeTempDb()
{
    std::random_device rd;
    std::mt19937       rng(rd());
    auto p = fs::temp_directory_path()
           / ("acc_pool_test_" + std::to_string(rng()) + ".db");
    return p;
}

// Spin up a DB so the pool has something to open against. The schema does
// not matter for these tests — just that the file resolves.
fs::path setupFreshDb()
{
    auto path = makeTempDb();
    // Touch the file by opening + dropping a connection.
    acc::db::Connection c{path};
    return path;
}

}  // namespace

TEST(ConnectionPoolTest, AcquireReturnsUsableConnection)
{
    auto path = setupFreshDb();
    auto pool = acc::db::ConnectionPool::create(path, /*maxIdle=*/4);

    auto c = pool->acquire();
    ASSERT_NE(c.get(), nullptr);
    // Run a trivial query — proves the conn is wired.
    c->executeRaw("CREATE TABLE IF NOT EXISTS t (x INTEGER);");
    c->executeRaw("INSERT INTO t(x) VALUES (1);");

    fs::remove(path);
}

TEST(ConnectionPoolTest, ReturnsConnectionToIdleListOnDrop)
{
    auto path = setupFreshDb();
    auto pool = acc::db::ConnectionPool::create(path, /*maxIdle=*/4);

    EXPECT_EQ(pool->idleCount(), 0u);
    {
        auto c = pool->acquire();
        EXPECT_NE(c.get(), nullptr);
        EXPECT_EQ(pool->idleCount(), 0u) << "in-use connection must not be idle";
    }
    EXPECT_EQ(pool->idleCount(), 1u) << "dropped connection must return to pool";

    fs::remove(path);
}

TEST(ConnectionPoolTest, ReusesIdleConnectionInsteadOfReopening)
{
    auto path = setupFreshDb();
    auto pool = acc::db::ConnectionPool::create(path, /*maxIdle=*/4);

    acc::db::Connection* firstRaw = nullptr;
    {
        auto c = pool->acquire();
        firstRaw = c.get();
    }
    // Second acquire must reuse the SAME underlying Connection object.
    auto c2 = pool->acquire();
    EXPECT_EQ(c2.get(), firstRaw)
        << "pool must reuse the idle connection, not open a fresh one";

    fs::remove(path);
}

TEST(ConnectionPoolTest, DropsConnectionWhenIdleCapReached)
{
    auto path = setupFreshDb();
    // maxIdle=2: a third returner must NOT be queued.
    auto pool = acc::db::ConnectionPool::create(path, /*maxIdle=*/2);

    std::vector<std::shared_ptr<acc::db::Connection>> three;
    three.push_back(pool->acquire());
    three.push_back(pool->acquire());
    three.push_back(pool->acquire());
    three.clear();  // Trigger all three returns.

    EXPECT_EQ(pool->idleCount(), 2u)
        << "idle cap of 2 must not be exceeded; extra conn must be discarded";

    fs::remove(path);
}

TEST(ConnectionPoolTest, RollbackOnReturnClearsDanglingTransaction)
{
    auto path = setupFreshDb();
    auto pool = acc::db::ConnectionPool::create(path, /*maxIdle=*/4);

    {
        auto c = pool->acquire();
        c->executeRaw("CREATE TABLE IF NOT EXISTS t (x INTEGER);");
        // Begin a transaction the caller forgot to commit.
        c->executeRaw("BEGIN;");
        c->executeRaw("INSERT INTO t(x) VALUES (42);");
        // c goes out of scope — pool's deleter must ROLLBACK to clear the
        // open transaction, NOT carry it into the next acquirer.
    }

    // Next acquire must see no open transaction (so begin/commit work).
    auto c2 = pool->acquire();
    c2->executeRaw("BEGIN;");
    c2->executeRaw("INSERT INTO t(x) VALUES (1);");
    c2->executeRaw("COMMIT;");
    // The forgotten 42 must have been rolled back; only the 1 we just
    // committed should be present.
    auto count = c2->prepare("SELECT COUNT(*) FROM t;");
    ASSERT_TRUE(count.step());
    EXPECT_EQ(count.columnInt(0), 1);

    fs::remove(path);
}

TEST(ConnectionPoolTest, DeleterSafeAfterPoolDestruction)
{
    auto path = setupFreshDb();
    std::shared_ptr<acc::db::Connection> straggler;
    {
        auto pool = acc::db::ConnectionPool::create(path, /*maxIdle=*/4);
        straggler = pool->acquire();
        // pool goes out of scope while straggler is still alive — the
        // deleter's weak_ptr to the pool will fail to lock; conn should
        // just be destroyed, no use-after-free.
    }
    straggler.reset();  // Triggers the deleter; must not crash.

    SUCCEED();
    fs::remove(path);
}
