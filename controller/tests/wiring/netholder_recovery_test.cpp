// SPDX-License-Identifier: Apache-2.0
//
// Tests for acc::wiring::NetholderRecovery. The component is driven via
// `runOnceForTest()` so we don't have to stand up the periodic loop;
// each test seeds the FakeDockerClient + DB to the desired shape, runs
// one tick, and asserts the call sequence.

#include "api/instances/service.hpp"
#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/instances_repo.hpp"
#include "docker/errors.hpp"
#include "wiring/netholder_recovery.hpp"

#include <drogon/utils/coroutine.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using acc::api::instances::IDockerClient;

namespace {

// Minimal FakeDockerClient sized for these tests — same call-recording
// shape as the service_test.cpp fake but with knobs for inspect to
// return configured states + a 404 toggle.
class FakeDockerClient : public IDockerClient {
public:
    struct Call {
        std::string verb;
        std::string id;
    };
    std::vector<Call> calls;

    // Per-id inspect script. Default: returns id with empty state
    // (startedAt = "" → recovery skips).
    std::unordered_map<std::string, acc::docker::ContainerInspectResult>
        inspects;
    // Per-id toggle: if true, inspect throws DockerNotFound (404).
    std::unordered_map<std::string, bool> inspectMissing;

    // createContainer returns id = "id-of-" + spec.name.
    drogon::Task<acc::docker::ContainerInspectResult> createContainer(
        const acc::docker::ContainerCreateSpec& spec) override
    {
        calls.push_back({"create", spec.name});
        acc::docker::ContainerInspectResult r;
        r.id = std::string{"id-of-"} + spec.name;
        r.name = spec.name;
        co_return r;
    }
    drogon::Task<void> startContainer(std::string_view id) override
    {
        calls.push_back({"start", std::string{id}});
        co_return;
    }
    drogon::Task<void> stopContainer(std::string_view id,
                                     std::chrono::seconds /*g*/) override
    {
        calls.push_back({"stop", std::string{id}});
        co_return;
    }
    drogon::Task<void> pauseContainer(std::string_view id) override
    {
        calls.push_back({"pause", std::string{id}});
        co_return;
    }
    drogon::Task<void> unpauseContainer(std::string_view id) override
    {
        calls.push_back({"unpause", std::string{id}});
        co_return;
    }
    drogon::Task<void> removeContainer(std::string_view id, bool /*f*/) override
    {
        calls.push_back({"remove", std::string{id}});
        if (auto it = inspectMissing.find(std::string{id});
            it != inspectMissing.end() && it->second) {
            throw acc::docker::DockerNotFound("", "not found");
        }
        co_return;
    }
    drogon::Task<acc::docker::ContainerInspectResult> inspectContainer(
        std::string_view id) override
    {
        calls.push_back({"inspect", std::string{id}});
        const auto key = std::string{id};
        if (auto m = inspectMissing.find(key);
            m != inspectMissing.end() && m->second) {
            throw acc::docker::DockerNotFound("", "not found");
        }
        if (auto h = inspects.find(key); h != inspects.end()) {
            co_return h->second;
        }
        acc::docker::ContainerInspectResult r;
        r.id = key;
        co_return r;
    }
};

// Build an in-memory SQLite DB with the migrations applied so the
// recovery component can listInstances against it.
fs::path migrationsDir()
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

struct DbFixture {
    fs::path                            path;
    std::shared_ptr<acc::db::Connection> conn;
    DbFixture()
    {
        std::random_device rd;
        std::mt19937       rng(rd());
        path = fs::temp_directory_path()
             / ("acc_netrec_" + std::to_string(rng()) + ".db");
        conn = std::make_shared<acc::db::Connection>(path);
        acc::db::Migrator m{*conn, migrationsDir()};
        m.applyAll();
    }
    ~DbFixture()
    {
        conn.reset();
        std::error_code ec;
        fs::remove(path, ec);
    }
};

// Insert a row with the minimum required columns for listInstances to
// return it. Ports must be unique across rows in the same DB due to the
// UNIQUE indexes.
void insertRow(acc::db::Connection& c, const std::string& id,
               const std::string& name, int udp, int tcp)
{
    acc::db::InstanceRow r;
    r.id           = id;
    r.name         = name;
    r.udpPort      = udp;
    r.tcpPort      = tcp;
    r.status       = "running";
    r.createdAt    = 1;
    r.updatedAt    = 1;
    r.configDir    = std::string{"/tmp/"} + id;
    r.containerId  = std::string{"container-"} + id;
    r.internalToken = std::string(64, 'a');
    r.controlToken  = std::string(64, 'b');
    acc::db::insertInstance(c, r);
}

acc::wiring::NetholderRecoveryDeps makeDeps(
    FakeDockerClient&                                      fake,
    std::shared_ptr<acc::db::Connection>                   conn,
    bool                                                   enabled = true)
{
    acc::wiring::NetholderRecoveryDeps d;
    d.docker                = &fake;
    d.connectionFactory     = [conn]() { return conn; };
    d.iptablesInitImage     = "acc-iptables-init:latest";
    d.lobbyKeepaliveEnabled = enabled;
    return d;
}

}  // namespace

// First observation of a started netholder fires init. The "ran already
// on create" case is unobservable from the recovery component; idempotency
// in setup.sh covers it.
TEST(NetholderRecoveryTest, FirstObservationFiresInit)
{
    DbFixture db;
    insertRow(*db.conn, "abc", "n1", 9231, 9232);

    FakeDockerClient fake;
    acc::docker::ContainerInspectResult net;
    net.id              = "netholder-abc";
    net.state.running   = true;
    net.state.startedAt = "2026-05-23T17:00:00.000000000Z";
    fake.inspects["netholder-abc"] = net;
    // Allow iptables-init's inspect to read a clean exit immediately.
    acc::docker::ContainerInspectResult exited;
    exited.state.running  = false;
    exited.state.exitCode = 0;
    fake.inspects["id-of-iptables-init-abc"] = exited;
    fake.inspectMissing["iptables-init-abc"]  = true;  // pre-clean 404

    acc::wiring::NetholderRecovery rec{makeDeps(fake, db.conn)};
    const auto reinits = drogon::sync_wait(rec.runOnceForTest());
    EXPECT_EQ(reinits, 1u);

    // Sequence: inspect netholder -> remove (404 swallowed) -> create
    // -> start -> inspect (sees exited).
    bool sawCreate = false, sawStart = false;
    for (const auto& c : fake.calls) {
        if (c.verb == "create" && c.id == "iptables-init-abc") sawCreate = true;
        if (c.verb == "start"  && c.id == "id-of-iptables-init-abc") sawStart = true;
    }
    EXPECT_TRUE(sawCreate);
    EXPECT_TRUE(sawStart);
}

// Second observation with the SAME startedAt must NOT re-fire init.
TEST(NetholderRecoveryTest, UnchangedStartedAtIsNoop)
{
    DbFixture db;
    insertRow(*db.conn, "abc", "n1", 9231, 9232);

    FakeDockerClient fake;
    acc::docker::ContainerInspectResult net;
    net.state.startedAt = "2026-05-23T17:00:00.000000000Z";
    fake.inspects["netholder-abc"] = net;
    acc::docker::ContainerInspectResult exited;
    exited.state.running  = false;
    exited.state.exitCode = 0;
    fake.inspects["id-of-iptables-init-abc"] = exited;
    fake.inspectMissing["iptables-init-abc"]  = true;

    acc::wiring::NetholderRecovery rec{makeDeps(fake, db.conn)};
    EXPECT_EQ(drogon::sync_wait(rec.runOnceForTest()), 1u);  // first tick fires
    const auto before = fake.calls.size();
    EXPECT_EQ(drogon::sync_wait(rec.runOnceForTest()), 0u);  // second tick — no change
    // Second tick must still inspect the netholder (otherwise we'd never
    // notice future restarts) but must NOT create/start a new init.
    int createsAfter = 0;
    for (std::size_t i = before; i < fake.calls.size(); ++i) {
        if (fake.calls[i].verb == "create") ++createsAfter;
    }
    EXPECT_EQ(createsAfter, 0);
}

// Changed startedAt on a subsequent observation MUST fire a re-init.
// This is the core regression-recovery the component exists for.
TEST(NetholderRecoveryTest, ChangedStartedAtFiresReinit)
{
    DbFixture db;
    insertRow(*db.conn, "abc", "n1", 9231, 9232);

    FakeDockerClient fake;
    acc::docker::ContainerInspectResult net;
    net.state.startedAt = "2026-05-23T17:00:00.000000000Z";
    fake.inspects["netholder-abc"] = net;
    acc::docker::ContainerInspectResult exited;
    exited.state.running = false;
    fake.inspects["id-of-iptables-init-abc"] = exited;
    fake.inspectMissing["iptables-init-abc"]  = true;

    acc::wiring::NetholderRecovery rec{makeDeps(fake, db.conn)};
    EXPECT_EQ(drogon::sync_wait(rec.runOnceForTest()), 1u);

    // Simulate a netholder restart by bumping its StartedAt.
    fake.inspects["netholder-abc"].state.startedAt =
        "2026-05-23T18:00:00.000000000Z";
    EXPECT_EQ(drogon::sync_wait(rec.runOnceForTest()), 1u)
        << "restart (new StartedAt) MUST trigger a re-init";
}

// Instances whose netholder doesn't exist (non-keepalive, mid-create)
// are skipped silently — no init fired, no spurious removeContainer.
TEST(NetholderRecoveryTest, MissingNetholderSkipsSilently)
{
    DbFixture db;
    insertRow(*db.conn, "abc", "n1", 9231, 9232);

    FakeDockerClient fake;
    fake.inspectMissing["netholder-abc"] = true;

    acc::wiring::NetholderRecovery rec{makeDeps(fake, db.conn)};
    EXPECT_EQ(drogon::sync_wait(rec.runOnceForTest()), 0u);

    for (const auto& c : fake.calls) {
        EXPECT_NE(c.verb, "create") << "no init should be created";
        EXPECT_NE(c.verb, "start")  << "no init should be started";
    }
}

// Keepalive disabled => component never inspects, never creates.
// start() is the gate; runOnceForTest bypasses it (the test only
// verifies that the explicit no-op path of an empty image string also
// short-circuits cleanly).
TEST(NetholderRecoveryTest, DisabledKeepaliveStartIsNoop)
{
    DbFixture db;
    insertRow(*db.conn, "abc", "n1", 9231, 9232);

    FakeDockerClient fake;
    auto deps = makeDeps(fake, db.conn, /*enabled=*/false);
    acc::wiring::NetholderRecovery rec{std::move(deps)};

    rec.start();  // disabled path — must return immediately
    rec.stop();   // also a no-op

    EXPECT_TRUE(fake.calls.empty())
        << "disabled keepalive must not poll docker";
}
