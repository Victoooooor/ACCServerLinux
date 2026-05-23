// SPDX-License-Identifier: Apache-2.0
//
// instances_repo: focus on the port allocator. CRUD round-trips are
// exercised incidentally to seed the table for the allocator tests.

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/instances_repo.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <random>
#include <string>

namespace fs = std::filesystem;
using acc::db::Connection;
using acc::db::InstanceRow;
using acc::db::Migrator;

namespace {

class TempDir {
public:
    TempDir()
    {
        std::random_device rd;
        std::mt19937       rng(rd());
        path_ = fs::temp_directory_path()
              / ("acc_inst_test_" + std::to_string(rng()) + "_"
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

struct Fixture {
    TempDir    dir;
    Connection conn;
    Fixture() : conn{dir.path() / "test.db"}
    {
        Migrator m(conn, findMigrationsDir());
        m.applyAll();
    }
};

// Build an InstanceRow with the given id/name/ports and otherwise-sane
// defaults. Avoids per-test boilerplate.
InstanceRow makeRow(std::string id, std::string name, int udp, int tcp)
{
    InstanceRow r;
    r.id        = std::move(id);
    r.name      = std::move(name);
    r.udpPort   = udp;
    r.tcpPort   = tcp;
    r.status    = "created";
    r.createdAt = 1;
    r.updatedAt = 1;
    r.configDir = "/srv/acc/cfg/" + r.id;
    return r;
}

}  // namespace

TEST(InstancesRepoTest, AllocatorEmptyTableReturnsBasePair)
{
    Fixture f;
    const auto p = acc::db::allocateNextPortPair(f.conn, /*basePort=*/9231,
                                                 /*maxSlots=*/10);
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p->first,  9231);
    EXPECT_EQ(p->second, 9232);
}

TEST(InstancesRepoTest, AllocatorSequentialAfterInserts)
{
    Fixture f;

    // Insert two instances at the first two slots, then expect slot 2.
    acc::db::insertInstance(f.conn, makeRow("a", "n1", 9231, 9232));
    acc::db::insertInstance(f.conn, makeRow("b", "n2", 9233, 9234));

    const auto p = acc::db::allocateNextPortPair(f.conn, 9231, 10);
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p->first,  9235);
    EXPECT_EQ(p->second, 9236);
}

TEST(InstancesRepoTest, AllocatorSkipsTakenPortsInTheMiddle)
{
    Fixture f;

    // Reserve the *second* slot only; the allocator should hand back the
    // first slot (the gap is filled, not skipped over).
    acc::db::insertInstance(f.conn, makeRow("a", "n1", 9233, 9234));

    const auto p1 = acc::db::allocateNextPortPair(f.conn, 9231, 10);
    ASSERT_TRUE(p1.has_value());
    EXPECT_EQ(p1->first,  9231);
    EXPECT_EQ(p1->second, 9232);

    // Now reserve the first slot too and re-query: should now pick slot 2.
    acc::db::insertInstance(f.conn, makeRow("b", "n2", 9231, 9232));
    const auto p2 = acc::db::allocateNextPortPair(f.conn, 9231, 10);
    ASSERT_TRUE(p2.has_value());
    EXPECT_EQ(p2->first,  9235);
    EXPECT_EQ(p2->second, 9236);
}

TEST(InstancesRepoTest, AllocatorReturnsNulloptWhenExhausted)
{
    Fixture f;

    // Fill all 3 slots, then ask for a 4th from a maxSlots=3 allocator.
    acc::db::insertInstance(f.conn, makeRow("a", "n1", 9231, 9232));
    acc::db::insertInstance(f.conn, makeRow("b", "n2", 9233, 9234));
    acc::db::insertInstance(f.conn, makeRow("c", "n3", 9235, 9236));

    const auto p = acc::db::allocateNextPortPair(f.conn, 9231, /*maxSlots=*/3);
    EXPECT_FALSE(p.has_value());
}

TEST(InstancesRepoTest, AllocatorTreatsUdpAndTcpAsSharedPool)
{
    Fixture f;

    // Pathological: an instance has taken what would be slot N's *udp*
    // port via its *tcp* assignment. The allocator must still avoid it.
    acc::db::insertInstance(f.conn, makeRow("x", "weird", 9001, 9233));

    const auto p = acc::db::allocateNextPortPair(f.conn, 9231, 10);
    ASSERT_TRUE(p.has_value());
    // Slot 0 (9231,9232) is fully free, so we'd take it...
    EXPECT_EQ(p->first,  9231);
    EXPECT_EQ(p->second, 9232);
    // ...but slot 1 (9233,9234) collides on udp == 9233 (taken as tcp
    // above). Verify by reserving slot 0 then asking again.
    acc::db::insertInstance(f.conn, makeRow("y", "slot0", 9231, 9232));
    const auto p2 = acc::db::allocateNextPortPair(f.conn, 9231, 10);
    ASSERT_TRUE(p2.has_value());
    EXPECT_EQ(p2->first,  9235);
    EXPECT_EQ(p2->second, 9236);
}

TEST(InstancesRepoTest, CrudRoundTrip)
{
    Fixture f;
    auto r = makeRow("uuid-1", "main", 9231, 9232);
    r.containerId = std::string{"c1"};
    // owner_user_id left null -- exercising the FK with a real user
    // belongs in the cross-repo integration suite, not here.

    acc::db::insertInstance(f.conn, r);

    const auto fetched = acc::db::findInstanceById(f.conn, "uuid-1");
    ASSERT_TRUE(fetched.has_value());
    EXPECT_EQ(*fetched, r);

    // Mutate + update.
    r.status        = "running";
    r.updatedAt     = 2;
    r.containerId   = std::string{"c1-new"};
    EXPECT_TRUE(acc::db::updateInstance(f.conn, r));

    const auto post = acc::db::findInstanceById(f.conn, "uuid-1");
    ASSERT_TRUE(post.has_value());
    EXPECT_EQ(post->status,      "running");
    EXPECT_EQ(*post->containerId, "c1-new");

    // listInstances returns the one we put in.
    EXPECT_EQ(acc::db::listInstances(f.conn).size(), 1u);

    // delete + verify.
    EXPECT_TRUE (acc::db::deleteInstance(f.conn, "uuid-1"));
    EXPECT_FALSE(acc::db::findInstanceById(f.conn, "uuid-1").has_value());
}

TEST(InstancesRepoTest, InternalTokenRoundTrip)
{
    Fixture f;

    // Row 1: no token (legacy pre-0002 shape).
    auto legacy = makeRow("legacy-id", "legacy", 9231, 9232);
    legacy.containerId  = std::string{"c-legacy"};
    legacy.internalToken = std::nullopt;
    acc::db::insertInstance(f.conn, legacy);

    // Row 2: 64-char hex token (what generateCallbackToken() produces).
    auto withTok = makeRow("tok-id", "tok", 9233, 9234);
    withTok.containerId   = std::string{"c-tok"};
    withTok.internalToken =
        std::string{"deadbeef0123456789abcdef0123456789abcdef"
                    "0123456789abcdef0123456789abcdef"};
    acc::db::insertInstance(f.conn, withTok);

    const auto a = acc::db::findInstanceById(f.conn, "legacy-id");
    ASSERT_TRUE(a.has_value());
    EXPECT_FALSE(a->internalToken.has_value());

    const auto b = acc::db::findInstanceById(f.conn, "tok-id");
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(b->internalToken.has_value());
    EXPECT_EQ(*b->internalToken, *withTok.internalToken);

    // Update path: rotate token on row 1.
    auto rotated = *a;
    rotated.internalToken = std::string{"newtoken"};
    EXPECT_TRUE(acc::db::updateInstance(f.conn, rotated));
    const auto a2 = acc::db::findInstanceById(f.conn, "legacy-id");
    ASSERT_TRUE(a2.has_value());
    ASSERT_TRUE(a2->internalToken.has_value());
    EXPECT_EQ(*a2->internalToken, "newtoken");
}

// Migration 0003 split the single internal_token into two columns. The
// repo must round-trip BOTH independently, and NULL on either must
// survive the round trip (legacy rows from pre-0003 deployments).
TEST(InstancesRepoTest, ControlTokenRoundTrip)
{
    Fixture f;

    // Row 1: pre-0003 row — only internal_token set; control_token NULL.
    auto legacy = makeRow("ct-legacy", "ct-legacy", 9241, 9242);
    legacy.containerId   = std::string{"c-ct-legacy"};
    legacy.internalToken = std::string{"old-internal-token"};
    // legacy.controlToken left as default std::nullopt.
    acc::db::insertInstance(f.conn, legacy);

    const auto a = acc::db::findInstanceById(f.conn, "ct-legacy");
    ASSERT_TRUE(a.has_value());
    EXPECT_FALSE(a->controlToken.has_value())
        << "pre-0003 rows should round-trip with control_token NULL";
    ASSERT_TRUE(a->internalToken.has_value());
    EXPECT_EQ(*a->internalToken, "old-internal-token");

    // Row 2: post-0003 row — distinct internal_token and control_token.
    auto both = makeRow("ct-both", "ct-both", 9243, 9244);
    both.containerId   = std::string{"c-ct-both"};
    both.internalToken = std::string{"internal-aaaa"};
    both.controlToken  = std::string{"control-zzzz"};
    acc::db::insertInstance(f.conn, both);

    const auto b = acc::db::findInstanceById(f.conn, "ct-both");
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(b->internalToken.has_value());
    ASSERT_TRUE(b->controlToken.has_value());
    EXPECT_EQ(*b->internalToken, "internal-aaaa");
    EXPECT_EQ(*b->controlToken,  "control-zzzz");
    // Critical: the two tokens are NOT mixed up by parseInstanceRow.
    EXPECT_NE(*b->internalToken, *b->controlToken);

    // Update path: backfill a control_token on the legacy row.
    auto upgraded = *a;
    upgraded.controlToken = std::string{"backfilled-control"};
    EXPECT_TRUE(acc::db::updateInstance(f.conn, upgraded));
    const auto a2 = acc::db::findInstanceById(f.conn, "ct-legacy");
    ASSERT_TRUE(a2.has_value());
    ASSERT_TRUE(a2->controlToken.has_value());
    EXPECT_EQ(*a2->controlToken, "backfilled-control");
    // internal_token must remain unchanged on this update path.
    ASSERT_TRUE(a2->internalToken.has_value());
    EXPECT_EQ(*a2->internalToken, "old-internal-token");
}
