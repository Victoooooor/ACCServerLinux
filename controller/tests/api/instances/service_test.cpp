// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for InstanceService.
//
// Strategy:
//   * IDockerClient and ISidecarManager are abstract interfaces declared
//     in api/instances/service.hpp specifically so we can inject in-process
//     fakes here without touching the real Docker daemon or the real
//     lazytainer image. The fakes record every call (kind + arg snapshot)
//     so the test can verify both the happy path and the rollback paths.
//   * Real SQLite + real on-disk config writes: those layers are already
//     covered by their own tests; here we want to assert that the service
//     wires them together correctly (port allocated, row inserted,
//     directory populated). Using the real implementations keeps the
//     integration honest — a mock SQLite would let regressions slip past
//     the schema constraints.
//   * Coroutines are driven via drogon::sync_wait so we don't have to
//     stand up an event loop. The Docker fake returns ready Tasks
//     (co_return) so sync_wait completes synchronously.

#include "api/instances/dto.hpp"
#include "api/instances/service.hpp"

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/instances_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include "docker/errors.hpp"
#include "docker/types.hpp"

#include "instance/config.hpp"
#include "instance/config_io.hpp"

#include "lazytainer/config.hpp"

#include <drogon/utils/coroutine.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace acc::api::instances;

// =========================================================================
// Fakes
// =========================================================================

namespace {

// Path resolution helper for the migrations directory — same trick used
// by tests/db and tests/auth so this test binary can run from any cwd.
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

fs::path makeTempRoot(std::string_view prefix)
{
    static std::atomic<int> counter{0};
    std::random_device rd;
    auto suffix = std::to_string(rd()) + "_"
                + std::to_string(::getpid()) + "_"
                + std::to_string(++counter);
    auto p = fs::temp_directory_path()
           / (std::string{prefix} + suffix);
    fs::create_directories(p);
    return p;
}

// ------------ FakeDockerClient ------------
//
// Records each call so tests can introspect. createContainer's response can
// be customised (return container-id, or throw a configured exception) so
// the rollback path is exercisable without monkey-patching.
class FakeDockerClient : public IDockerClient {
public:
    struct Call {
        std::string verb;
        std::string id;
    };

    std::vector<Call> calls;
    std::optional<acc::docker::ContainerCreateSpec> lastCreateSpec;

    // Configurable behaviour for createContainer.
    std::function<acc::docker::ContainerInspectResult(
        const acc::docker::ContainerCreateSpec&)> createImpl =
        [](const acc::docker::ContainerCreateSpec& spec) {
            acc::docker::ContainerInspectResult r;
            r.id   = "container-" + spec.name;
            r.name = spec.name;
            return r;
        };

    drogon::Task<acc::docker::ContainerInspectResult> createContainer(
        const acc::docker::ContainerCreateSpec& spec) override
    {
        calls.push_back({"create", spec.name});
        lastCreateSpec = spec;
        co_return createImpl(spec);
    }
    drogon::Task<void> startContainer(std::string_view id) override
    {
        calls.push_back({"start", std::string{id}});
        co_return;
    }
    drogon::Task<void> stopContainer(std::string_view id,
                                     std::chrono::seconds /*grace*/) override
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
    drogon::Task<void> removeContainer(std::string_view id, bool /*force*/) override
    {
        calls.push_back({"remove", std::string{id}});
        co_return;
    }
    drogon::Task<acc::docker::ContainerInspectResult> inspectContainer(
        std::string_view id) override
    {
        calls.push_back({"inspect", std::string{id}});
        acc::docker::ContainerInspectResult r;
        r.id = std::string{id};
        co_return r;
    }
};

// ------------ FakeSidecarManager ------------
class FakeSidecarManager : public ISidecarManager {
public:
    struct Call {
        std::string verb;
        std::string id;
    };
    std::vector<Call> calls;

    // Last cfg passed to spawn(). Lets tests assert callbackToken /
    // callback URL plumbing without parsing through the env vector the
    // real SidecarManager would emit.
    std::optional<acc::lazytainer::SidecarConfig> lastSpawnCfg;

    std::function<std::string(const acc::lazytainer::SidecarConfig&)> spawnImpl =
        [](const acc::lazytainer::SidecarConfig& cfg) {
            return std::string{"sidecar-"} + cfg.instanceId;
        };

    drogon::Task<std::string> spawn(
        const acc::lazytainer::SidecarConfig& cfg) override
    {
        calls.push_back({"spawn", cfg.instanceId});
        lastSpawnCfg = cfg;
        co_return spawnImpl(cfg);
    }
    drogon::Task<void> destroy(std::string_view sidecarId) override
    {
        calls.push_back({"destroy", std::string{sidecarId}});
        co_return;
    }
    drogon::Task<std::string> recreate(
        std::string_view oldSidecarId,
        const acc::lazytainer::SidecarConfig& newCfg) override
    {
        calls.push_back({"recreate", std::string{oldSidecarId}});
        co_return std::string{"sidecar-"} + newCfg.instanceId;
    }
};

// ------------ Test fixture ------------
class InstanceServiceTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        dbDir_     = makeTempRoot("acc_svc_db_");
        configRoot_ = makeTempRoot("acc_svc_cfg_");
        dbPath_    = dbDir_ / "test.db";
        conn_      = std::make_shared<acc::db::Connection>(dbPath_);
        acc::db::Migrator mig{*conn_, findMigrationsDir()};
        mig.applyAll();

        // Seed a user so ownerUserId references resolve.
        acc::db::User u{};
        u.username     = "owner-alice";
        u.passwordHash = "$2b$12$abcdefghijklmnopqrstuv";
        u.role         = acc::db::Role::Admin;
        u.createdAt    = 1;
        ownerId_       = acc::db::insertUser(*conn_, u);

        fake_docker_  = std::make_unique<FakeDockerClient>();
        fake_sidecar_ = std::make_unique<FakeSidecarManager>();

        deps_.connectionFactory = [this] { return conn_; };
        deps_.docker            = fake_docker_.get();
        deps_.sidecar           = fake_sidecar_.get();
        deps_.configRoot        = configRoot_;
        deps_.accImage          = "acc-server-wine:test";
        deps_.maxPortSlots      = 100;
        deps_.basePort          = 9231;
        deps_.now               = [] { return std::int64_t{42}; };

        // Set a generous cap so existing tests don't hit it accidentally.
        deps_.maxInstances = 100;

        service_ = std::make_unique<InstanceService>(deps_);
    }

    void TearDown() override
    {
        service_.reset();
        conn_.reset();
        std::error_code ec;
        fs::remove_all(dbDir_, ec);
        fs::remove_all(configRoot_, ec);
    }

    // Build a minimal valid CreateInstanceRequest.
    CreateInstanceRequest makeRequest(std::string name = "race-1")
    {
        CreateInstanceRequest r;
        r.name = std::move(name);
        r.config.settings.serverName = "Test Server";
        r.config.event.track         = "imola";
        return r;
    }

    fs::path                                  dbDir_;
    fs::path                                  configRoot_;
    fs::path                                  dbPath_;
    std::shared_ptr<acc::db::Connection>      conn_;
    std::int64_t                              ownerId_{0};
    std::unique_ptr<FakeDockerClient>         fake_docker_;
    std::unique_ptr<FakeSidecarManager>       fake_sidecar_;
    ServiceDeps                               deps_;
    std::unique_ptr<InstanceService>          service_;
};

}  // namespace

// =========================================================================
// create() — happy path
// =========================================================================

TEST_F(InstanceServiceTest, CreateHappyPathAllocatesPortWritesConfigInsertsRow)
{
    auto detail = drogon::sync_wait(
        service_->create(makeRequest("happy"), ownerId_));

    // ---- DTO shape ----
    EXPECT_FALSE(detail.summary.id.empty());
    EXPECT_EQ(detail.summary.name, "happy");
    EXPECT_EQ(detail.summary.status, "created");
    EXPECT_EQ(detail.summary.udpPort, 9231);   // first slot for basePort=9231
    EXPECT_EQ(detail.summary.tcpPort, 9232);
    EXPECT_EQ(detail.summary.ownerUsername, std::string{"owner-alice"});
    ASSERT_TRUE(detail.containerId.has_value());
    EXPECT_FALSE(detail.containerId->empty());
    ASSERT_TRUE(detail.sidecarContainerId.has_value());
    EXPECT_FALSE(detail.sidecarContainerId->empty());

    // ---- DB row ----
    auto row = acc::db::findInstanceById(*conn_, detail.summary.id);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->name, "happy");
    EXPECT_EQ(row->status, "created");
    EXPECT_EQ(row->udpPort, 9231);
    EXPECT_EQ(row->tcpPort, 9232);
    EXPECT_EQ(row->createdAt, 42);
    EXPECT_EQ(row->updatedAt, 42);
    EXPECT_EQ(row->ownerUserId, ownerId_);

    // ---- Docker side-effects ----
    ASSERT_GE(fake_docker_->calls.size(), 1u);
    EXPECT_EQ(fake_docker_->calls.front().verb, "create");
    // Container NOT started (architecture: create=stopped state).
    for (const auto& c : fake_docker_->calls) {
        EXPECT_NE(c.verb, "start") << "create() must NOT start the container";
    }

    // ---- Sidecar side-effects ----
    ASSERT_EQ(fake_sidecar_->calls.size(), 1u);
    EXPECT_EQ(fake_sidecar_->calls.front().verb, "spawn");
    EXPECT_EQ(fake_sidecar_->calls.front().id, detail.summary.id);

    // ---- On-disk config ----
    auto cfgDir = configRoot_ / detail.summary.id;
    EXPECT_TRUE(fs::exists(cfgDir / "settings.json"));
    EXPECT_TRUE(fs::exists(cfgDir / "configuration.json"));
    auto onDisk = acc::instance::readInstanceConfig(cfgDir);
    EXPECT_EQ(onDisk.configuration.udpPort, 9231);
    EXPECT_EQ(onDisk.configuration.tcpPort, 9232);
    EXPECT_EQ(onDisk.settings.serverName, "Test Server");
}

TEST_F(InstanceServiceTest, CreateRefusesEmptyServerName)
{
    auto req = makeRequest("empty-server-name");
    req.config.settings.serverName = "";
    EXPECT_THROW({
        drogon::sync_wait(service_->create(req, ownerId_));
    }, InstanceConflictError);
}

TEST_F(InstanceServiceTest, CreateGeneratesInternalTokenAndPlumbsToSidecar)
{
    // Default deps_.controllerInternalUrl ("http://acc-controller:8080") gets
    // the callback path activated, which is the only condition under
    // which we expect a token to be emitted.
    auto detail = drogon::sync_wait(
        service_->create(makeRequest("with-token"), ownerId_));

    // Row carries a token (64 hex chars from generateCallbackToken()).
    auto row = acc::db::findInstanceById(*conn_, detail.summary.id);
    ASSERT_TRUE(row.has_value());
    ASSERT_TRUE(row->internalToken.has_value());
    EXPECT_EQ(row->internalToken->size(), 64u);
    for (char c : *row->internalToken) {
        EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))
            << "non-hex char in token: " << c;
    }

    // Sidecar received the same token + the matching callback URLs.
    ASSERT_TRUE(fake_sidecar_->lastSpawnCfg.has_value());
    EXPECT_EQ(fake_sidecar_->lastSpawnCfg->callbackToken,
              *row->internalToken);
    EXPECT_NE(fake_sidecar_->lastSpawnCfg->pauseCallbackUrl.find(
                  "/api/internal/instances/"), std::string::npos);
    EXPECT_NE(fake_sidecar_->lastSpawnCfg->wakeCallbackUrl.find(
                  "/api/internal/instances/"), std::string::npos);
}

TEST_F(InstanceServiceTest, CreateOmitsTokenWhenCallbackUrlDisabled)
{
    // Empty controllerInternalUrl disables the callback path; we still
    // generate a token at the DB layer (rotation hygiene) but the
    // sidecar cfg should NOT carry callback URLs nor token (the env
    // would point a token at a non-existent endpoint).
    deps_.controllerInternalUrl = "";
    service_ = std::make_unique<InstanceService>(deps_);

    auto detail = drogon::sync_wait(
        service_->create(makeRequest("no-callback"), ownerId_));

    ASSERT_TRUE(fake_sidecar_->lastSpawnCfg.has_value());
    EXPECT_TRUE(fake_sidecar_->lastSpawnCfg->callbackToken.empty());
    EXPECT_TRUE(fake_sidecar_->lastSpawnCfg->pauseCallbackUrl.empty());
    EXPECT_TRUE(fake_sidecar_->lastSpawnCfg->wakeCallbackUrl.empty());
    // Row still stores the token — keeps the DB schema consistent and
    // lets a future callback-enabled redeploy use the existing row.
    auto row = acc::db::findInstanceById(*conn_, detail.summary.id);
    ASSERT_TRUE(row.has_value());
    EXPECT_TRUE(row->internalToken.has_value());
    EXPECT_EQ(row->internalToken->size(), 64u);
}

TEST_F(InstanceServiceTest, GetInternalTokenReturnsStoredValue)
{
    auto detail = drogon::sync_wait(
        service_->create(makeRequest("token-lookup"), ownerId_));

    auto opt = service_->getInternalToken(detail.summary.id);
    ASSERT_TRUE(opt.has_value());
    EXPECT_FALSE(opt->empty());
    EXPECT_EQ(opt->size(), 64u);

    // Bogus id -> nullopt (handler maps to 404).
    EXPECT_FALSE(service_->getInternalToken("does-not-exist").has_value());
}

TEST_F(InstanceServiceTest, GetInternalTokenSurfacesNullAsEmptyString)
{
    // Insert a row directly with internalToken=nullopt to simulate the
    // legacy pre-0002 shape (the controller never produced such a row
    // post-0002, but a long-running deployment may still carry them).
    acc::db::InstanceRow legacy;
    legacy.id        = "legacy-id";
    legacy.name      = "legacy";
    legacy.udpPort   = 9301;
    legacy.tcpPort   = 9302;
    legacy.status    = "stopped";
    legacy.createdAt = 1;
    legacy.updatedAt = 1;
    legacy.configDir = (configRoot_ / "legacy-id").string();
    legacy.internalToken = std::nullopt;
    acc::db::insertInstance(*conn_, legacy);

    auto opt = service_->getInternalToken("legacy-id");
    ASSERT_TRUE(opt.has_value());
    EXPECT_TRUE(opt->empty()) << "legacy row should surface as empty string";
}

TEST_F(InstanceServiceTest, GenerateCallbackTokenProducesHex)
{
    const auto a = generateCallbackToken();
    const auto b = generateCallbackToken();
    EXPECT_EQ(a.size(), 64u);
    EXPECT_EQ(b.size(), 64u);
    EXPECT_NE(a, b);
    for (char c : a) {
        EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }
}

TEST_F(InstanceServiceTest, CreateRefusesDuplicateName)
{
    drogon::sync_wait(service_->create(makeRequest("dup"), ownerId_));
    EXPECT_THROW({
        drogon::sync_wait(service_->create(makeRequest("dup"), ownerId_));
    }, InstanceConflictError);
}

// =========================================================================
// create() — max-instance cap (H2 fix)
// =========================================================================

TEST_F(InstanceServiceTest, CreateRefusesWhenAtMaxInstances)
{
    // Set cap to 1, create one instance — the second must be rejected.
    deps_.maxInstances = 1;
    service_ = std::make_unique<InstanceService>(deps_);

    drogon::sync_wait(service_->create(makeRequest("cap-first"), ownerId_));

    EXPECT_THROW({
        drogon::sync_wait(service_->create(makeRequest("cap-second"), ownerId_));
    }, InstanceConflictError)
        << "second create() must throw InstanceConflictError when maxInstances=1";
}

TEST_F(InstanceServiceTest, CreateAllowedAtExactlyCapMinus1)
{
    // With a cap of 2, we can create exactly 2 instances (0 and 1 are ok;
    // the 3rd is refused). Verify the boundary is >= (not >).
    deps_.maxInstances = 2;
    service_ = std::make_unique<InstanceService>(deps_);

    drogon::sync_wait(service_->create(makeRequest("cap-a"), ownerId_));
    drogon::sync_wait(service_->create(makeRequest("cap-b"), ownerId_));

    EXPECT_THROW({
        drogon::sync_wait(service_->create(makeRequest("cap-c"), ownerId_));
    }, InstanceConflictError)
        << "third create() must throw InstanceConflictError when maxInstances=2";
}

TEST_F(InstanceServiceTest, MaxInstancesZeroMeansUnlimited)
{
    // maxInstances=0 disables the cap entirely. Create two instances without
    // hitting a limit error.
    deps_.maxInstances = 0;
    service_ = std::make_unique<InstanceService>(deps_);

    // Should not throw even with the cap logically disabled.
    EXPECT_NO_THROW({
        drogon::sync_wait(service_->create(makeRequest("uncapped-a"), ownerId_));
        drogon::sync_wait(service_->create(makeRequest("uncapped-b"), ownerId_));
    });
}

// =========================================================================
// create() — rollback on failure
// =========================================================================

TEST_F(InstanceServiceTest, CreateRollsBackOnDockerCreateFailure)
{
    // Configure the fake to throw on createContainer.
    fake_docker_->createImpl =
        [](const acc::docker::ContainerCreateSpec&)
            -> acc::docker::ContainerInspectResult {
            throw acc::docker::DockerServerError(500, "internal", "boom");
        };

    EXPECT_THROW({
        drogon::sync_wait(service_->create(makeRequest("doomed"), ownerId_));
    }, acc::docker::DockerError);

    // Post-Phase-B order: sidecar spawn happens BEFORE the game container is
    // created (so iptables-init can resolve wake-proxy DNS). When the docker
    // create then fails, rollback must have already destroyed the sidecar.
    bool sawSpawn = false, sawDestroy = false;
    for (const auto& c : fake_sidecar_->calls) {
        if (c.verb == "spawn")   sawSpawn   = true;
        if (c.verb == "destroy") sawDestroy = true;
    }
    EXPECT_TRUE(sawSpawn)   << "sidecar must spawn before the game container";
    EXPECT_TRUE(sawDestroy) << "rollback must destroy the sidecar on failure";

    // DB row was NOT inserted.
    EXPECT_FALSE(acc::db::findInstanceByName(*conn_, "doomed").has_value());

    // The next allocateNextPortPair call still hands out 9231/9232 — i.e.
    // the failed allocation did NOT consume the port pair.
    auto next = acc::db::allocateNextPortPair(*conn_, 9231, 100);
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(next->first, 9231);
    EXPECT_EQ(next->second, 9232);

    // Config dir was cleaned up (best-effort rollback removed it). Because
    // the writeInstanceConfig happens BEFORE createContainer, we expect the
    // rollback's remove_all() to have deleted it. We can't address it by
    // uuid (id not returned on failure), but we can verify the configRoot
    // is otherwise empty / contains nothing left behind.
    int leftover = 0;
    for (const auto& e : fs::directory_iterator(configRoot_)) {
        (void)e;
        ++leftover;
    }
    EXPECT_EQ(leftover, 0);
}

TEST_F(InstanceServiceTest, CreateRollsBackOnSidecarSpawnFailure)
{
    fake_sidecar_->spawnImpl =
        [](const acc::lazytainer::SidecarConfig&) -> std::string {
            throw std::runtime_error("sidecar exploded");
        };

    EXPECT_THROW({
        drogon::sync_wait(service_->create(makeRequest("sidecar-doom"),
                                            ownerId_));
    }, std::exception);

    // Post-Phase-B order: sidecar is spawned BEFORE the game container.
    // When the sidecar spawn fails, no game container was ever created, so
    // there is nothing to remove. (The non-keepalive path also doesn't
    // create a netholder, so the only rollback action is removing the
    // on-disk config dir — verified below.)
    for (const auto& c : fake_docker_->calls) {
        EXPECT_NE(c.verb, "create")
            << "no game container should be created when sidecar spawn fails";
        EXPECT_NE(c.verb, "remove")
            << "nothing to remove if game container was never created";
    }

    // DB row absent.
    EXPECT_FALSE(acc::db::findInstanceByName(*conn_,
                                              "sidecar-doom").has_value());

    // Config dir was cleaned up.
    int leftover = 0;
    for (const auto& e : fs::directory_iterator(configRoot_)) {
        (void)e; ++leftover;
    }
    EXPECT_EQ(leftover, 0);
}

// =========================================================================
// State transitions
// =========================================================================

TEST_F(InstanceServiceTest, StartTransitionsCreatedToRunning)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("s1"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    auto row = acc::db::findInstanceById(*conn_, d.summary.id);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->status, "running");
}

TEST_F(InstanceServiceTest, StartRefusesAlreadyRunning)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("s2"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    EXPECT_THROW({
        drogon::sync_wait(service_->start(d.summary.id));
    }, InstanceConflictError);
}

TEST_F(InstanceServiceTest, StartRefusesPausedInstance)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("s3"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->pause(d.summary.id));
    EXPECT_THROW({
        drogon::sync_wait(service_->start(d.summary.id));
    }, InstanceConflictError);
}

TEST_F(InstanceServiceTest, PauseRefusesAlreadyPaused)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("p1"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->pause(d.summary.id));
    EXPECT_THROW({
        drogon::sync_wait(service_->pause(d.summary.id));
    }, InstanceConflictError);
}

TEST_F(InstanceServiceTest, PauseRefusesStoppedInstance)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("p2"), ownerId_));
    // Never started -> status="created"; pause must refuse.
    EXPECT_THROW({
        drogon::sync_wait(service_->pause(d.summary.id));
    }, InstanceConflictError);
}

TEST_F(InstanceServiceTest, WakeRefusesNonPausedInstance)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("w1"), ownerId_));
    EXPECT_THROW({
        drogon::sync_wait(service_->wake(d.summary.id));
    }, InstanceConflictError);

    drogon::sync_wait(service_->start(d.summary.id));
    EXPECT_THROW({
        drogon::sync_wait(service_->wake(d.summary.id));
    }, InstanceConflictError);
}

TEST_F(InstanceServiceTest, WakeTransitionsPausedToRunning)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("w2"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->pause(d.summary.id));
    drogon::sync_wait(service_->wake(d.summary.id));
    auto row = acc::db::findInstanceById(*conn_, d.summary.id);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->status, "running");
}

TEST_F(InstanceServiceTest, StopOnStoppedInstanceIsNoOp)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("st1"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->stop(d.summary.id));

    // Clear the docker call log; re-running stop must NOT touch docker.
    const auto callsBefore = fake_docker_->calls.size();
    drogon::sync_wait(service_->stop(d.summary.id));
    EXPECT_EQ(fake_docker_->calls.size(), callsBefore)
        << "stop on already-stopped instance must be a no-op";
}

TEST_F(InstanceServiceTest, StopFromPausedTransitionsToStopped)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("st2"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->pause(d.summary.id));
    drogon::sync_wait(service_->stop(d.summary.id));
    auto row = acc::db::findInstanceById(*conn_, d.summary.id);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->status, "stopped");
}

// =========================================================================
// Log-tail lifecycle hooks (onInstanceStarted / onInstanceStopped)
//
// These hooks are how main.cpp drives the LogTailer: without them the WS
// /ws/instance/<id>/logs endpoint subscribes to an event bus that nothing
// ever publishes to. We assert the service fires them at the right moments
// with the right arguments. The hooks themselves are no-ops by default so
// every other test in this file is unaffected.
// =========================================================================

namespace {
struct TailHookSpy {
    std::vector<std::pair<std::string, std::string>> started;  // (id, containerId)
    std::vector<std::string>                         stopped;  // (id)
};
}  // namespace

TEST_F(InstanceServiceTest, StartFiresOnInstanceStartedWithContainerId)
{
    TailHookSpy spy;
    deps_.onInstanceStarted = [&spy](const std::string& id,
                                     const std::string& containerId) {
        spy.started.push_back({id, containerId});
    };
    deps_.onInstanceStopped = [&spy](const std::string& id) {
        spy.stopped.push_back(id);
    };
    service_ = std::make_unique<InstanceService>(deps_);

    auto d = drogon::sync_wait(service_->create(makeRequest("tail-start"), ownerId_));
    ASSERT_TRUE(d.containerId.has_value());

    // create() must NOT start tailing (container isn't running yet).
    EXPECT_TRUE(spy.started.empty())
        << "create() must not fire onInstanceStarted";

    drogon::sync_wait(service_->start(d.summary.id));

    ASSERT_EQ(spy.started.size(), 1u);
    EXPECT_EQ(spy.started.front().first, d.summary.id);
    EXPECT_EQ(spy.started.front().second, *d.containerId)
        << "tail must target the instance's docker container id";
    EXPECT_TRUE(spy.stopped.empty());
}

TEST_F(InstanceServiceTest, StopFiresOnInstanceStopped)
{
    TailHookSpy spy;
    deps_.onInstanceStopped = [&spy](const std::string& id) {
        spy.stopped.push_back(id);
    };
    service_ = std::make_unique<InstanceService>(deps_);

    auto d = drogon::sync_wait(service_->create(makeRequest("tail-stop"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->stop(d.summary.id));

    ASSERT_EQ(spy.stopped.size(), 1u);
    EXPECT_EQ(spy.stopped.front(), d.summary.id);
}

TEST_F(InstanceServiceTest, RemoveFiresOnInstanceStopped)
{
    TailHookSpy spy;
    deps_.onInstanceStopped = [&spy](const std::string& id) {
        spy.stopped.push_back(id);
    };
    service_ = std::make_unique<InstanceService>(deps_);

    auto d = drogon::sync_wait(service_->create(makeRequest("tail-rm"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->remove(d.summary.id));

    // At least one stop signal for this id (stop() during remove may also
    // fire it; the tail's stop() is idempotent so duplicates are harmless).
    ASSERT_FALSE(spy.stopped.empty());
    for (const auto& s : spy.stopped) EXPECT_EQ(s, d.summary.id);
}

TEST_F(InstanceServiceTest, PauseWakeDoNotReFireTailHooks)
{
    // A docker pause/unpause keeps the container — and its log follow-stream
    // — alive, so the tail must NOT be torn down on pause nor re-armed on
    // wake. Only the initial start fires onInstanceStarted.
    TailHookSpy spy;
    deps_.onInstanceStarted = [&spy](const std::string& id,
                                     const std::string& containerId) {
        spy.started.push_back({id, containerId});
    };
    deps_.onInstanceStopped = [&spy](const std::string& id) {
        spy.stopped.push_back(id);
    };
    service_ = std::make_unique<InstanceService>(deps_);

    auto d = drogon::sync_wait(service_->create(makeRequest("tail-pw"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->pause(d.summary.id));
    drogon::sync_wait(service_->wake(d.summary.id));

    EXPECT_EQ(spy.started.size(), 1u) << "wake must not re-fire onInstanceStarted";
    EXPECT_TRUE(spy.stopped.empty())  << "pause must not fire onInstanceStopped";
}

TEST_F(InstanceServiceTest, NotFoundExceptionsForUnknownId)
{
    EXPECT_THROW({
        drogon::sync_wait(service_->start("no-such-id"));
    }, InstanceNotFound);
    EXPECT_THROW({
        drogon::sync_wait(service_->pause("no-such-id"));
    }, InstanceNotFound);
    EXPECT_THROW({
        drogon::sync_wait(service_->wake("no-such-id"));
    }, InstanceNotFound);
    EXPECT_THROW({
        drogon::sync_wait(service_->stop("no-such-id"));
    }, InstanceNotFound);
}

// =========================================================================
// remove()
// =========================================================================

TEST_F(InstanceServiceTest, RemoveEnsuresStoppedBeforeRemoving)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("rm1"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    fake_docker_->calls.clear();
    fake_sidecar_->calls.clear();

    const bool ok = drogon::sync_wait(service_->remove(d.summary.id));
    EXPECT_TRUE(ok);

    // Sequence: stop docker container -> destroy sidecar -> remove docker container.
    int posStop = -1, posRemove = -1;
    bool sawSidecarDestroy = false;
    for (std::size_t i = 0; i < fake_docker_->calls.size(); ++i) {
        if (fake_docker_->calls[i].verb == "stop")
            posStop   = static_cast<int>(i);
        if (fake_docker_->calls[i].verb == "remove")
            posRemove = static_cast<int>(i);
    }
    for (const auto& c : fake_sidecar_->calls) {
        if (c.verb == "destroy") sawSidecarDestroy = true;
    }
    EXPECT_GE(posStop, 0)   << "running instance must be stopped first";
    EXPECT_GE(posRemove, 0) << "container must be removed";
    EXPECT_LT(posStop, posRemove);
    EXPECT_TRUE(sawSidecarDestroy);

    // DB row gone.
    EXPECT_FALSE(acc::db::findInstanceById(*conn_, d.summary.id).has_value());

    // Config directory gone.
    EXPECT_FALSE(fs::exists(configRoot_ / d.summary.id));
}

TEST_F(InstanceServiceTest, RemoveOnUnknownIdReturnsFalse)
{
    EXPECT_FALSE(drogon::sync_wait(service_->remove("no-such-id")));
}

TEST_F(InstanceServiceTest, RemoveSkipsStopForCreatedInstance)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("rm2"), ownerId_));
    fake_docker_->calls.clear();
    drogon::sync_wait(service_->remove(d.summary.id));

    // Created instance was never started; remove must NOT call stop.
    for (const auto& c : fake_docker_->calls) {
        EXPECT_NE(c.verb, "stop")
            << "remove on created-but-not-started instance must skip stop";
    }
}

// =========================================================================
// updateConfig
// =========================================================================

TEST_F(InstanceServiceTest, UpdateConfigRefusedWhileRunning)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("u1"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    auto cfg = d.config;
    cfg.settings.serverName = "new name";
    EXPECT_THROW({
        drogon::sync_wait(service_->updateConfig(d.summary.id, cfg));
    }, InstanceConflictError);
}

TEST_F(InstanceServiceTest, UpdateConfigAllowedWhilePaused)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("u2"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->pause(d.summary.id));
    auto cfg = d.config;
    cfg.settings.serverName = "paused-rename";
    drogon::sync_wait(service_->updateConfig(d.summary.id, cfg));

    auto onDisk = acc::instance::readInstanceConfig(configRoot_ / d.summary.id);
    EXPECT_EQ(onDisk.settings.serverName, "paused-rename");
}

TEST_F(InstanceServiceTest, UpdateConfigPreservesAllocatedPorts)
{
    auto d = drogon::sync_wait(service_->create(makeRequest("u3"), ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->stop(d.summary.id));
    // Caller posts a config where they clobbered the port — service must
    // restore the allocated value before write.
    auto cfg = d.config;
    cfg.configuration.udpPort = 1;
    cfg.configuration.tcpPort = 2;
    drogon::sync_wait(service_->updateConfig(d.summary.id, cfg));

    auto onDisk = acc::instance::readInstanceConfig(configRoot_ / d.summary.id);
    EXPECT_EQ(onDisk.configuration.udpPort, d.summary.udpPort);
    EXPECT_EQ(onDisk.configuration.tcpPort, d.summary.tcpPort);
}

// audit-security.md F4 + "leave blank to keep current" pattern.
//
// Verifies the full lifecycle: create-with-passwords -> on-disk reflects ABC ->
// updateConfig with all three password fields EMPTY preserves ABC on disk
// (frontend will send empty after viewing the scrubbed GET response) ->
// updateConfig with non-empty XYZ overwrites on disk.
TEST_F(InstanceServiceTest,
       UpdateConfigEmptyPasswordKeepsExistingAndNonEmptyOverwrites)
{
    auto req = makeRequest("pw-merge");
    req.config.settings.password          = "ABC-join";
    req.config.settings.adminPassword     = "ABC-admin";
    req.config.settings.spectatorPassword = "ABC-spec";
    auto d = drogon::sync_wait(service_->create(req, ownerId_));
    drogon::sync_wait(service_->start(d.summary.id));
    drogon::sync_wait(service_->stop(d.summary.id));

    // ---- Sanity: passwords landed on disk during create() ----
    {
        auto onDisk = acc::instance::readInstanceConfig(
            configRoot_ / d.summary.id);
        EXPECT_EQ(onDisk.settings.password,          "ABC-join");
        EXPECT_EQ(onDisk.settings.adminPassword,     "ABC-admin");
        EXPECT_EQ(onDisk.settings.spectatorPassword, "ABC-spec");
    }

    // ---- updateConfig with all three password fields empty ----
    // This is what the SPA sends after a viewer/admin opens the form: the
    // GET response had passwords scrubbed to "", the user changes something
    // else (e.g. serverName), the empty passwords come back to the
    // controller — merge must restore ABC.
    {
        auto cfg = d.config;
        cfg.settings.serverName        = "renamed-but-keep-passwords";
        cfg.settings.password          = "";
        cfg.settings.adminPassword     = "";
        cfg.settings.spectatorPassword = "";
        drogon::sync_wait(service_->updateConfig(d.summary.id, cfg));

        auto onDisk = acc::instance::readInstanceConfig(
            configRoot_ / d.summary.id);
        EXPECT_EQ(onDisk.settings.serverName,        "renamed-but-keep-passwords");
        EXPECT_EQ(onDisk.settings.password,          "ABC-join");
        EXPECT_EQ(onDisk.settings.adminPassword,     "ABC-admin");
        EXPECT_EQ(onDisk.settings.spectatorPassword, "ABC-spec");
    }

    // ---- updateConfig with non-empty new passwords ----
    // Now the user actually typed new values in the form: those must
    // overwrite the on-disk values.
    {
        auto cfg = d.config;
        cfg.settings.password          = "XYZ-join";
        cfg.settings.adminPassword     = "XYZ-admin";
        cfg.settings.spectatorPassword = "XYZ-spec";
        drogon::sync_wait(service_->updateConfig(d.summary.id, cfg));

        auto onDisk = acc::instance::readInstanceConfig(
            configRoot_ / d.summary.id);
        EXPECT_EQ(onDisk.settings.password,          "XYZ-join");
        EXPECT_EQ(onDisk.settings.adminPassword,     "XYZ-admin");
        EXPECT_EQ(onDisk.settings.spectatorPassword, "XYZ-spec");
    }

    // ---- Mixed: one new, two empty ----
    // Verify field independence — only the field with a non-empty incoming
    // value is overwritten, the other two stay XYZ from the previous step.
    {
        auto cfg = d.config;
        cfg.settings.password          = "";          // keep XYZ-join
        cfg.settings.adminPassword     = "newAdmin";  // overwrite
        cfg.settings.spectatorPassword = "";          // keep XYZ-spec
        drogon::sync_wait(service_->updateConfig(d.summary.id, cfg));

        auto onDisk = acc::instance::readInstanceConfig(
            configRoot_ / d.summary.id);
        EXPECT_EQ(onDisk.settings.password,          "XYZ-join");
        EXPECT_EQ(onDisk.settings.adminPassword,     "newAdmin");
        EXPECT_EQ(onDisk.settings.spectatorPassword, "XYZ-spec");
    }
}

// audit-security.md F4 — passwords MUST NOT be echoed back in any read
// response. The DTO scrubber is the single source of truth, so we test
// it directly here; the GET-config handler uses the standalone-overload
// (covered by handlers e2e), GET-instance uses the InstanceDetail
// overload (covered here).
TEST(InstanceServiceFreeHelpers,
     InstanceDetailToJsonStripsSettingsPasswords)
{
    InstanceDetail d;
    d.summary.id        = "abc";
    d.summary.name      = "n";
    d.summary.status    = "stopped";
    d.summary.udpPort   = 9231;
    d.summary.tcpPort   = 9232;
    d.summary.createdAt = 0;
    d.config.settings.serverName        = "S";
    d.config.settings.password          = "join-pw";
    d.config.settings.adminPassword     = "admin-pw";
    d.config.settings.spectatorPassword = "spec-pw";

    auto j = d.toJson();
    ASSERT_TRUE(j.isMember("config"));
    ASSERT_TRUE(j["config"].isMember("settings"));
    const auto& s = j["config"]["settings"];
    EXPECT_EQ(s["password"].asString(),          "");
    EXPECT_EQ(s["adminPassword"].asString(),     "");
    EXPECT_EQ(s["spectatorPassword"].asString(), "");

    // Non-password fields are preserved.
    EXPECT_EQ(s["serverName"].asString(), "S");

    // Source struct is unchanged (defensive copy inside toJson).
    EXPECT_EQ(d.config.settings.password,          "join-pw");
    EXPECT_EQ(d.config.settings.adminPassword,     "admin-pw");
    EXPECT_EQ(d.config.settings.spectatorPassword, "spec-pw");
}

TEST(InstanceServiceFreeHelpers, MergePasswordsFromExistingHonoursEmptySentinel)
{
    acc::instance::SettingsConfig existing;
    existing.password          = "old-join";
    existing.adminPassword     = "old-admin";
    existing.spectatorPassword = "old-spec";

    // All empty -> all three restored from existing.
    {
        acc::instance::SettingsConfig incoming;   // defaults -> all ""
        mergePasswordsFromExisting(incoming, existing);
        EXPECT_EQ(incoming.password,          "old-join");
        EXPECT_EQ(incoming.adminPassword,     "old-admin");
        EXPECT_EQ(incoming.spectatorPassword, "old-spec");
    }

    // All non-empty -> none touched.
    {
        acc::instance::SettingsConfig incoming;
        incoming.password          = "new-join";
        incoming.adminPassword     = "new-admin";
        incoming.spectatorPassword = "new-spec";
        mergePasswordsFromExisting(incoming, existing);
        EXPECT_EQ(incoming.password,          "new-join");
        EXPECT_EQ(incoming.adminPassword,     "new-admin");
        EXPECT_EQ(incoming.spectatorPassword, "new-spec");
    }

    // Mixed (only adminPassword provided).
    {
        acc::instance::SettingsConfig incoming;
        incoming.adminPassword = "only-admin";
        mergePasswordsFromExisting(incoming, existing);
        EXPECT_EQ(incoming.password,          "old-join");
        EXPECT_EQ(incoming.adminPassword,     "only-admin");
        EXPECT_EQ(incoming.spectatorPassword, "old-spec");
    }
}

// =========================================================================
// Free helpers
// =========================================================================

TEST(InstanceServiceFreeHelpers, GenerateInstanceUuidIsUnique)
{
    auto a = generateInstanceUuid();
    auto b = generateInstanceUuid();
    EXPECT_NE(a, b);
    EXPECT_EQ(a.size(), 36u);          // 8-4-4-4-12 with dashes
    EXPECT_EQ(a[8],  '-');
    EXPECT_EQ(a[13], '-');
    EXPECT_EQ(a[18], '-');
    EXPECT_EQ(a[23], '-');
    // Version nibble at offset 14 (after "xxxxxxxx-xxxx-") must be '4'.
    EXPECT_EQ(a[14], '4');
}

TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecCarriesInstanceIdLabel)
{
    // lazytainer.group label is gone; acc.controller.instance_id replaces it
    // as the sole discovery label for docker-ps filter (gotcha #10).
    auto spec = buildAccContainerSpec(
        "abc-id", "test-image:1", 9231, 9232,
        fs::path{"/tmp/cfg"}, fs::path{});
    EXPECT_EQ(spec.labels.count("lazytainer.group"), 0u)
        << "lazytainer.group must not be set on bridged instances";
    ASSERT_EQ(spec.labels.count("acc.controller.instance_id"), 1u);
    EXPECT_EQ(spec.labels.at("acc.controller.instance_id"), "abc-id");
}

TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecBridgedNetwork)
{
    // Instances run on the acc-instances bridge, not host-net.
    auto spec = buildAccContainerSpec(
        "id", "img", 9231, 9232, fs::path{"/cfg"}, fs::path{});
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "acc-instances");
}

TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecMountsConfigDirRW)
{
    auto spec = buildAccContainerSpec(
        "id", "img", 9231, 9232, fs::path{"/cfg/abc"}, fs::path{});
    bool found = false;
    for (const auto& m : spec.mounts) {
        if (m.target == "/opt/server/cfg") {
            EXPECT_EQ(m.source, "/cfg/abc");
            EXPECT_FALSE(m.readOnly);
            EXPECT_EQ(m.type, "bind");
            found = true;
        }
    }
    EXPECT_TRUE(found);
}

TEST(InstanceServiceFreeHelpers, IsValidInstanceNameMatchesAuthPolicy)
{
    EXPECT_TRUE(isValidInstanceName("ok"));
    EXPECT_TRUE(isValidInstanceName("race-night-1.0_alpha"));
    EXPECT_FALSE(isValidInstanceName(""));
    EXPECT_FALSE(isValidInstanceName("../etc/passwd"));
    EXPECT_FALSE(isValidInstanceName("has space"));
    EXPECT_FALSE(isValidInstanceName(std::string(65, 'a')));
}

// Security N3 — isValidInstanceIdForUrl is the SSRF gate at every wake-
// proxy URL construction. Anything that would let an attacker substitute
// a different bridge host (path traversal, hostname injection,
// percent-encoded escapes, IPs, internal service names) MUST be rejected.
TEST(InstanceServiceFreeHelpers, IsValidInstanceIdForUrlAcceptsOnlyUuidV4Shape)
{
    // A real generated UUID is the only acceptable input.
    const std::string ok = generateInstanceUuid();
    ASSERT_EQ(ok.size(), 36u);
    EXPECT_TRUE(isValidInstanceIdForUrl(ok));

    // Reject every shape mutation we can think of.
    EXPECT_FALSE(isValidInstanceIdForUrl(""));
    EXPECT_FALSE(isValidInstanceIdForUrl("acc-controller"));        // service name
    EXPECT_FALSE(isValidInstanceIdForUrl("127.0.0.1"));             // ip
    EXPECT_FALSE(isValidInstanceIdForUrl("../" + ok));              // traversal
    EXPECT_FALSE(isValidInstanceIdForUrl(ok + ":9091/evil"));       // port + path injection
    EXPECT_FALSE(isValidInstanceIdForUrl(ok.substr(0, 35)));        // 35 chars
    EXPECT_FALSE(isValidInstanceIdForUrl(ok + "0"));                // 37 chars
    EXPECT_FALSE(isValidInstanceIdForUrl(
        "AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA"));                   // uppercase
    EXPECT_FALSE(isValidInstanceIdForUrl(
        "00000000_0000_0000_0000_000000000000"));                   // wrong sep
    EXPECT_FALSE(isValidInstanceIdForUrl(
        "00000000-0000-0000-0000-00000000000g"));                   // non-hex digit
    // The "." that would normally appear in an SSRF target host is rejected.
    EXPECT_FALSE(isValidInstanceIdForUrl(
        "00000000.0000.0000.0000.000000000000"));
}

// =========================================================================
// H1 — Resource limits (audit-security-selfhosted.md)
// =========================================================================

// buildAccContainerSpec must wire memory/nanoCpus/pidsLimit into the spec
// when non-zero values are supplied, so the Docker daemon actually enforces
// the cap. The free-function form is used here so the test can supply exact
// values without going through ServiceDeps.
TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecSetsResourceLimitsWhenNonZero)
{
    const int64_t mem  = 2LL * 1024 * 1024 * 1024;  // 2 GiB
    const int64_t cpu  = 2'000'000'000LL;             // 2 CPUs
    const int64_t pids = 512;

    auto spec = buildAccContainerSpec(
        "lim-id", "acc-server-wine:test", 9231, 9232,
        fs::path{"/tmp/cfg"}, fs::path{},
        mem, cpu, pids);

    ASSERT_TRUE(spec.memoryBytes.has_value());
    EXPECT_EQ(*spec.memoryBytes, mem);

    ASSERT_TRUE(spec.nanoCpus.has_value());
    EXPECT_EQ(*spec.nanoCpus, cpu);

    ASSERT_TRUE(spec.pidsLimit.has_value());
    EXPECT_EQ(*spec.pidsLimit, pids);
}

TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecOmitsLimitsWhenZero)
{
    // Passing 0 for any limit must leave the optional unset (Docker
    // "absent == daemon default" semantics). This lets operators who
    // explicitly set CONTROLLER_INSTANCE_*=0 opt out of a cap.
    auto spec = buildAccContainerSpec(
        "nolim-id", "acc-server-wine:test", 9231, 9232,
        fs::path{"/tmp/cfg"}, fs::path{},
        /*memoryBytes=*/0, /*nanoCpus=*/0, /*pidsLimit=*/0);

    EXPECT_FALSE(spec.memoryBytes.has_value());
    EXPECT_FALSE(spec.nanoCpus.has_value());
    EXPECT_FALSE(spec.pidsLimit.has_value());
}

// Verify the full create() path flows limits from ServiceDeps into the spec
// that is handed to the Docker fake.
TEST_F(InstanceServiceTest, CreatePassesResourceLimitsToDockerSpec)
{
    deps_.instanceMemoryBytes = 1LL * 1024 * 1024 * 1024;  // 1 GiB
    deps_.instanceNanoCpus    = 1'000'000'000LL;             // 1 CPU
    deps_.instancePidsLimit   = 256;
    service_ = std::make_unique<InstanceService>(deps_);

    drogon::sync_wait(service_->create(makeRequest("limits-test"), ownerId_));

    ASSERT_TRUE(fake_docker_->lastCreateSpec.has_value());
    const auto& spec = *fake_docker_->lastCreateSpec;

    ASSERT_TRUE(spec.memoryBytes.has_value());
    EXPECT_EQ(*spec.memoryBytes, 1LL * 1024 * 1024 * 1024);

    ASSERT_TRUE(spec.nanoCpus.has_value());
    EXPECT_EQ(*spec.nanoCpus, 1'000'000'000LL);

    ASSERT_TRUE(spec.pidsLimit.has_value());
    EXPECT_EQ(*spec.pidsLimit, 256LL);
}

// =========================================================================
// Task 7 — bridge networking (de-host-net)
// =========================================================================

// buildAccContainerSpec must use the instance network name (not "host"),
// and must set exposedPorts for docker-ps visibility, but must NOT set
// host portBindings on the instance (the wake-proxy sidecar publishes those).
TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecBridgedNotHostNet)
{
    auto spec = buildAccContainerSpec(
        "uuid-1", "acc-server-wine:latest", 9231, 9232,
        fs::path{"/srv/acc/cfg/uuid-1"}, fs::path{"/srv/acc/binary"},
        0, 0, 0, "", "", false,
        "acc-instances");
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_NE(*spec.networkMode, "host")
        << "instance must NOT use host networking (C1 security fix)";
    EXPECT_EQ(*spec.networkMode, "acc-instances");
}

TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecExposedPortsSetNoHostBindings)
{
    auto spec = buildAccContainerSpec(
        "uuid-1", "acc-server-wine:latest", 9231, 9232,
        fs::path{"/srv/acc/cfg/uuid-1"}, fs::path{},
        0, 0, 0, "", "", false,
        "acc-instances");

    // exposedPorts must be set (docker ps visibility for operator).
    bool hasUdp = false, hasTcp = false;
    for (const auto& p : spec.exposedPorts) {
        if (p.port == 9231 && p.proto == "udp") hasUdp = true;
        if (p.port == 9232 && p.proto == "tcp") hasTcp = true;
    }
    EXPECT_TRUE(hasUdp) << "exposedPorts must include UDP game port";
    EXPECT_TRUE(hasTcp) << "exposedPorts must include TCP game port";

    // Instance must NOT publish on the host — the wake-proxy sidecar owns
    // the host publish (Task 8 / design §5).
    EXPECT_TRUE(spec.portBindings.empty())
        << "instance must have no host portBindings (proxy publishes)";
}

TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecDropsLazytainerGroupLabel)
{
    // The lazytainer.group label is not needed for wake-proxy discovery
    // (the proxy uses Docker DNS name, not label scanning). Dropping it
    // also removes a subtle self-pause bug. Keep acc.controller.instance_id.
    auto spec = buildAccContainerSpec(
        "abc-id", "test-image:1", 9231, 9232,
        fs::path{"/tmp/cfg"}, fs::path{},
        0, 0, 0, "", "", false,
        "acc-instances");

    EXPECT_EQ(spec.labels.count("lazytainer.group"), 0u)
        << "lazytainer.group label must not appear on bridged instances";
    ASSERT_EQ(spec.labels.count("acc.controller.instance_id"), 1u)
        << "acc.controller.instance_id must still be present (docker ps filter)";
    EXPECT_EQ(spec.labels.at("acc.controller.instance_id"), "abc-id");
}

// Default network is "acc-instances" when no explicit network is supplied.
TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecDefaultNetworkIsAccInstances)
{
    // No instanceNetwork argument — should default to "acc-instances".
    auto spec = buildAccContainerSpec(
        "id", "img", 9231, 9232, fs::path{"/cfg"}, fs::path{});
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "acc-instances");
}

// Healthcheck override: every controller-spawned acc-server-wine container
// must have the image's HEALTHCHECK suppressed via Test=["NONE"] on the
// create spec. Background: Docker 29 + cgroup-v2 implicitly unfreezes the
// freezer cgroup to run healthcheck exec — defeating docker pause. The
// controller has its own state authority + wake-proxy idle reporting, so
// the image-level HEALTHCHECK is redundant + harmful for paused instances.
// See types.hpp disableHealthcheck comment and audit-security-selfhosted.md
// round-2 N7.
TEST(InstanceServiceFreeHelpers, BuildAccContainerSpecDisablesHealthcheck)
{
    auto spec = buildAccContainerSpec(
        "id", "img", 9231, 9232, fs::path{"/cfg"}, fs::path{});
    ASSERT_TRUE(spec.disableHealthcheck.has_value());
    EXPECT_TRUE(*spec.disableHealthcheck);
}

// ServiceDeps.instanceNetwork flows through to the container spec.
TEST_F(InstanceServiceTest, CreatePassesInstanceNetworkToDockerSpec)
{
    deps_.instanceNetwork = "my-custom-net";
    service_ = std::make_unique<InstanceService>(deps_);

    drogon::sync_wait(service_->create(makeRequest("net-test"), ownerId_));

    ASSERT_TRUE(fake_docker_->lastCreateSpec.has_value());
    const auto& spec = *fake_docker_->lastCreateSpec;
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "my-custom-net");
}

// ServiceDeps.instanceNetwork must also flow into the SidecarConfig so the
// wake-proxy joins the same Docker bridge as the ACC instance. Without this
// the proxy's DNS lookup of acc-instance-<id> resolves to nothing and
// wake-on-packet silently breaks when the operator uses a non-default network.
TEST_F(InstanceServiceTest, CreatePassesInstanceNetworkToSidecarConfig)
{
    deps_.instanceNetwork = "custom-bridge-99";
    service_ = std::make_unique<InstanceService>(deps_);

    drogon::sync_wait(service_->create(makeRequest("sidecar-net-test"), ownerId_));

    ASSERT_TRUE(fake_sidecar_->lastSpawnCfg.has_value());
    EXPECT_EQ(fake_sidecar_->lastSpawnCfg->network, "custom-bridge-99")
        << "sidecar must join the same network as its paired ACC instance";
}

// =========================================================================
// Phase B: lobby-keepalive helpers (netholder + iptables-init specs)
// =========================================================================

TEST(InstanceServiceFreeHelpers, BuildNetholderSpec_NamedPerInstance_OnBridge)
{
    auto spec = buildNetholderSpec("abc-id", "alpine:3.21", "acc-instances");
    EXPECT_EQ(spec.name, "netholder-abc-id");
    EXPECT_EQ(spec.image, "alpine:3.21");
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "acc-instances");
    // Pause container only ever runs `sleep infinity`.
    ASSERT_EQ(spec.cmd.size(), 2u);
    EXPECT_EQ(spec.cmd[0], "sleep");
    EXPECT_EQ(spec.cmd[1], "infinity");
}

TEST(InstanceServiceFreeHelpers, BuildNetholderSpec_HardenedPosture)
{
    auto spec = buildNetholderSpec("abc-id", "alpine:3.21");
    // cap_drop ALL, no-new-privileges, read-only rootfs, nobody user. Tight.
    EXPECT_EQ(spec.capDrop, std::vector<std::string>{"ALL"});
    EXPECT_TRUE(spec.capAdd.empty()) << "netholder must NEVER hold any cap";
    EXPECT_EQ(spec.securityOpt,
              std::vector<std::string>{"no-new-privileges:true"});
    ASSERT_TRUE(spec.readonlyRootfs.has_value());
    EXPECT_TRUE(*spec.readonlyRootfs);
    ASSERT_TRUE(spec.user.has_value());
    EXPECT_EQ(*spec.user, "65534:65534");
    // Tight resource cap — sleep needs almost nothing.
    ASSERT_TRUE(spec.memoryBytes.has_value());
    EXPECT_LE(*spec.memoryBytes, 32LL * 1024 * 1024);
    ASSERT_TRUE(spec.pidsLimit.has_value());
    EXPECT_LE(*spec.pidsLimit, 32);
}

TEST(InstanceServiceFreeHelpers, BuildNetholderSpec_RestartsOnHostReboot)
{
    auto spec = buildNetholderSpec("abc-id", "alpine:3.21");
    // The shared netns dies with the netholder; on host/daemon restart the
    // netholder MUST come back so the iptables rule + lobby session can be
    // re-armed by the controller's reconciler.
    ASSERT_TRUE(spec.restartPolicy.has_value());
    EXPECT_EQ(spec.restartPolicy->name, "unless-stopped");
}

TEST(InstanceServiceFreeHelpers, BuildIptablesInitSpec_JoinsNetholderNetns)
{
    auto spec = buildIptablesInitSpec("abc-id", "acc-iptables-init:latest",
                                       "wake-proxy-abc-id");
    EXPECT_EQ(spec.image, "acc-iptables-init:latest");
    ASSERT_TRUE(spec.networkMode.has_value());
    EXPECT_EQ(*spec.networkMode, "container:netholder-abc-id")
        << "init must share the netholder's netns so iptables writes there";
}

TEST(InstanceServiceFreeHelpers, BuildIptablesInitSpec_OnlyNetAdminAdded)
{
    auto spec = buildIptablesInitSpec("abc-id", "acc-iptables-init:latest",
                                       "wake-proxy-abc-id");
    EXPECT_EQ(spec.capDrop, std::vector<std::string>{"ALL"});
    ASSERT_EQ(spec.capAdd.size(), 1u);
    EXPECT_EQ(spec.capAdd[0], "NET_ADMIN")
        << "init must hold NET_ADMIN (and nothing else)";
    EXPECT_EQ(spec.securityOpt,
              std::vector<std::string>{"no-new-privileges:true"});
}

TEST(InstanceServiceFreeHelpers, BuildIptablesInitSpec_EnvDrivesSetupSh)
{
    auto spec = buildIptablesInitSpec("abc-id", "acc-iptables-init:latest",
                                       "wake-proxy-abc-id",
                                       "131.153.158.178", 909, 9090);
    auto has = [&](const std::string& kv) {
        for (const auto& e : spec.env) if (e == kv) return true;
        return false;
    };
    EXPECT_TRUE(has("WAKE_PROXY_HOST=wake-proxy-abc-id"));
    EXPECT_TRUE(has("KUNOS_IP=131.153.158.178"));
    EXPECT_TRUE(has("KUNOS_PORT=909"));
    EXPECT_TRUE(has("WAKE_PROXY_PORT=9090"));
}

TEST_F(InstanceServiceTest, CreateWithLobbyKeepaliveSpawnsNetholderAndInitInCorrectOrder)
{
    deps_.lobbyKeepaliveEnabled = true;
    service_ = std::make_unique<InstanceService>(deps_);

    auto detail = drogon::sync_wait(
        service_->create(makeRequest("with-keepalive"), ownerId_));

    // Trace the docker call sequence. With keepalive on:
    //   netholder create, netholder start,
    //   iptables-init create, iptables-init start, ...inspect (polled)...,
    //   game container create.
    // Sidecar spawn happens between netholder-start and init-create; it's on
    // the sidecar fake, not the docker fake.
    std::vector<std::string> dockerVerbs;
    for (const auto& c : fake_docker_->calls) dockerVerbs.push_back(c.verb);

    // First two docker calls must be netholder create + start.
    ASSERT_GE(dockerVerbs.size(), 2u);
    EXPECT_EQ(dockerVerbs[0], "create");
    EXPECT_EQ(dockerVerbs[1], "start");

    // Sidecar spawned exactly once, with upstreamHost pointing at the
    // netholder (the game container has no DNS entry of its own under
    // container:netholder-<id> netns sharing).
    ASSERT_TRUE(fake_sidecar_->lastSpawnCfg.has_value());
    EXPECT_EQ(fake_sidecar_->lastSpawnCfg->upstreamHost,
              std::string{"netholder-"} + detail.summary.id);

    // The game container's spec.networkMode flipped to container:netholder-<id>.
    ASSERT_TRUE(fake_docker_->lastCreateSpec.has_value());
    const auto& gameSpec = *fake_docker_->lastCreateSpec;
    ASSERT_TRUE(gameSpec.networkMode.has_value());
    EXPECT_EQ(*gameSpec.networkMode,
              std::string{"container:netholder-"} + detail.summary.id);
    EXPECT_EQ(gameSpec.capDrop, std::vector<std::string>{"ALL"})
        << "game container must still drop ALL caps — netholder owns the netns";
    EXPECT_TRUE(gameSpec.capAdd.empty())
        << "no caps added to the game container under keepalive";
}

TEST_F(InstanceServiceTest, CreateWithLobbyKeepaliveDisabled_SkipsNetholderEntirely)
{
    // Default: lobbyKeepaliveEnabled = false. No netholder, no init container,
    // no upstreamHost override. networkMode = the configured instanceNetwork.
    auto detail = drogon::sync_wait(
        service_->create(makeRequest("classic"), ownerId_));

    // Only ONE docker container is created: the game container itself.
    int created = 0;
    for (const auto& c : fake_docker_->calls) if (c.verb == "create") ++created;
    EXPECT_EQ(created, 1)
        << "without keepalive the controller must NOT spawn a netholder or init";

    // Sidecar still spawned (it's always needed for UDP NAT + idle detection)
    // — but no upstreamHost override.
    ASSERT_TRUE(fake_sidecar_->lastSpawnCfg.has_value());
    EXPECT_TRUE(fake_sidecar_->lastSpawnCfg->upstreamHost.empty())
        << "sidecar falls back to acc-instance-<id> when keepalive is off";

    // Game container is on the plain bridge, not in a netholder netns.
    ASSERT_TRUE(fake_docker_->lastCreateSpec.has_value());
    ASSERT_TRUE(fake_docker_->lastCreateSpec->networkMode.has_value());
    EXPECT_EQ(*fake_docker_->lastCreateSpec->networkMode, "acc-instances");

    EXPECT_EQ(detail.summary.status, "created");
}

TEST(InstanceServiceFreeHelpers, BuildIptablesInitSpec_AutoRemoveAfterExit)
{
    auto spec = buildIptablesInitSpec("abc-id", "acc-iptables-init:latest",
                                       "wake-proxy-abc-id");
    // The init runs once and exits; autoRemove avoids accumulating dead
    // containers in `docker ps -a` over the operator's lifetime.
    ASSERT_TRUE(spec.autoRemove.has_value());
    EXPECT_TRUE(*spec.autoRemove);
}

// =========================================================================
// buildMemReclaimSpec — Tier-A hardening invariants
//
// Every field on this spec is security-relevant; the threat-model analysis
// in acc-memreclaim/README.md only holds if every hardening flag the
// controller emits actually lands on the container. These tests guard the
// posture against future regressions: anyone who weakens the spec breaks a
// test and has to justify it in review.
// =========================================================================

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_NameAndImage)
{
    const std::string cid(64, '0');
    auto spec = buildMemReclaimSpec("inst-abc", cid, "acc-memreclaim:latest");
    EXPECT_EQ(spec.name, "memreclaim-inst-abc");
    EXPECT_EQ(spec.image, "acc-memreclaim:latest");
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_CapDropAllExceptDacOverride)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    // The whole hardening posture rests on these two lines: drop the
    // default cap set entirely, then add ONLY the narrow cap that
    // bypasses DAC on the bind-mounted file. Adding any other cap here
    // expands the blast radius of an image compromise.
    ASSERT_EQ(spec.capDrop.size(), 1u);
    EXPECT_EQ(spec.capDrop[0], "ALL");
    ASSERT_EQ(spec.capAdd.size(), 1u);
    EXPECT_EQ(spec.capAdd[0], "DAC_OVERRIDE");
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_NetworkNone)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    ASSERT_TRUE(spec.networkMode.has_value());
    // network=none means no veth, no DNS, no peer reachability — the
    // sidecar literally cannot talk to anything other than the kernel.
    EXPECT_EQ(*spec.networkMode, "none");
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_NoNewPrivilegesSet)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    bool seen = false;
    for (const auto& opt : spec.securityOpt) {
        if (opt == "no-new-privileges:true") { seen = true; break; }
    }
    EXPECT_TRUE(seen) << "no-new-privileges must be set to block setuid escalation";
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_ReadonlyRootfsWithTmpfs)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    ASSERT_TRUE(spec.readonlyRootfs.has_value());
    EXPECT_TRUE(*spec.readonlyRootfs);
    // /tmp tmpfs is the ONLY writable surface besides the bind-mounted
    // cgroup file. Verifies the upper bound on tmpfs size so a compromised
    // binary cannot exhaust host memory via tmpfs writes.
    ASSERT_EQ(spec.tmpfs.size(), 1u);
    EXPECT_EQ(spec.tmpfs[0].first, "/tmp");
    EXPECT_NE(spec.tmpfs[0].second.find("size="), std::string::npos);
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_ResourceLimits)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    ASSERT_TRUE(spec.memoryBytes.has_value());
    ASSERT_TRUE(spec.nanoCpus.has_value());
    ASSERT_TRUE(spec.pidsLimit.has_value());
    EXPECT_LE(*spec.memoryBytes, 64LL * 1024 * 1024);
    EXPECT_LE(*spec.nanoCpus,    1'000'000'000LL);  // <= 1 CPU
    EXPECT_LE(*spec.pidsLimit,   32);
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_AutoRemove)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    ASSERT_TRUE(spec.autoRemove.has_value());
    EXPECT_TRUE(*spec.autoRemove);
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_BindMountsExactlyOneCgroupFile)
{
    const std::string cid(64, 'a');
    auto spec = buildMemReclaimSpec(
        "inst-xyz", cid, "acc-memreclaim:latest");
    // Tier-A's most important invariant: EXACTLY one bind mount, and it
    // points at ONE container's memory.reclaim file — not at the cgroup
    // root or anywhere else. A regression to a broader mount widens the
    // blast radius from "DoS this one container" to "DoS any cgroup".
    ASSERT_EQ(spec.mounts.size(), 1u);
    const auto& m = spec.mounts[0];
    EXPECT_EQ(m.type, "bind");
    EXPECT_FALSE(m.readOnly);
    EXPECT_EQ(m.target, "/r");
    // Source MUST be the systemd-cgroup driver path for this specific
    // container id, AND end with /memory.reclaim — never a directory.
    const std::string expected =
        std::string{"/sys/fs/cgroup/system.slice/docker-"} + cid + ".scope/memory.reclaim";
    EXPECT_EQ(m.source, expected);
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_BytesEnvDefaultMaxInt64)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    bool seenMax = false;
    for (const auto& e : spec.env) {
        if (e == "BYTES=9223372036854775807") { seenMax = true; break; }
    }
    EXPECT_TRUE(seenMax) << "default BYTES must be max int64 — kernel clamps to actual RSS";
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_BytesEnvOverrideForwarded)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest", 1048576);
    bool seen = false;
    for (const auto& e : spec.env) {
        if (e == "BYTES=1048576") { seen = true; break; }
    }
    EXPECT_TRUE(seen) << "explicit byte count must reach the binary";
}

TEST(InstanceServiceFreeHelpers, BuildMemReclaimSpec_LabelsCarryInstanceAndRole)
{
    auto spec = buildMemReclaimSpec(
        "inst-abc", std::string(64, '0'), "acc-memreclaim:latest");
    // The operator-tooling expectation is that every controller-spawned
    // container is queryable by label. memreclaim follows the same
    // contract as netholder + iptables-init.
    EXPECT_EQ(spec.labels.at("acc.controller.instance_id"), "inst-abc");
    EXPECT_EQ(spec.labels.at("acc.controller.role"),        "memreclaim");
}
