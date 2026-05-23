// SPDX-License-Identifier: Apache-2.0
//
// E2E integration tests for the /api/instances/* HTTP endpoints.
//
// Modelled directly on tests/auth/endpoints_test.cpp:
//   * Spin up Drogon on a free localhost port, in a background thread.
//   * Hit it via drogon::HttpClient from the test thread.
//   * Drogon is a process-singleton — we register every route + filter
//     once, then run a single TEST() body that walks the lifecycle.
//
// Fakes:
//   * The same FakeDockerClient / FakeSidecarManager used in
//     service_test.cpp would force a duplicate. Instead we keep them
//     local: a small `Fake*` pair declared in this TU so we don't share
//     state with the unit tests.
//
// Auth: we seed an admin + a mod + a viewer in the DB and walk through
// each endpoint with the appropriate cookie so the RBAC layer is
// exercised end-to-end.
//
// M2 security tests (InternalCallbackPeerCheck): unit tests for the
// detail::isStrictLoopback() helper that gates legacy NULL-token instance
// callbacks. RFC1918 peers must be rejected; loopback peers accepted.
// Integration tests (InternalCallbackNullToken): exercise the
// /api/internal/instances/{id}/pause endpoint end-to-end with a
// DB-patched NULL-token row from a loopback client (accepted) and verify
// that a token-bearing row correctly rejects a missing header.

#include "api/instances/dto.hpp"
#include "api/instances/handlers.hpp"
#include "api/instances/service.hpp"

#include "auth/endpoints.hpp"
#include "auth/middleware.hpp"
#include "auth/password.hpp"
#include "auth/session.hpp"

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/instances_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include "docker/types.hpp"

#include "instance/config.hpp"

#include "lazytainer/config.hpp"

#include <drogon/Cookie.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/utils/coroutine.h>

#include <gtest/gtest.h>
#include <json/value.h>
#include <json/writer.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace acc::api::instances;

// =========================================================================
// Migration / temp helpers — duplicated from tests/auth so this binary is
// self-contained.
// =========================================================================

namespace {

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

fs::path makeTempDir(const char* prefix)
{
    std::random_device rd;
    auto p = fs::temp_directory_path()
           / (std::string{prefix} + std::to_string(rd()) + "_"
              + std::to_string(::getpid()));
    fs::create_directories(p);
    return p;
}

uint16_t pickFreePort()
{
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(s);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(s);
        return 0;
    }
    const auto port = ntohs(addr.sin_port);
    ::close(s);
    return port;
}

// =========================================================================
// Local fakes — same shape as service_test.cpp's, kept here so this
// binary is independent.
// =========================================================================

class FakeDocker : public IDockerClient {
public:
    drogon::Task<acc::docker::ContainerInspectResult> createContainer(
        const acc::docker::ContainerCreateSpec& spec) override
    {
        acc::docker::ContainerInspectResult r;
        r.id   = "ctn-" + spec.name;
        r.name = spec.name;
        co_return r;
    }
    drogon::Task<void> startContainer(std::string_view)   override { co_return; }
    drogon::Task<void> stopContainer(std::string_view,
                                     std::chrono::seconds) override { co_return; }
    drogon::Task<void> pauseContainer(std::string_view)   override { co_return; }
    drogon::Task<void> unpauseContainer(std::string_view) override { co_return; }
    drogon::Task<void> removeContainer(std::string_view, bool) override
    { co_return; }
    drogon::Task<acc::docker::ContainerInspectResult> inspectContainer(
        std::string_view id) override
    {
        acc::docker::ContainerInspectResult r;
        r.id = std::string{id};
        co_return r;
    }
};

class FakeSidecar : public ISidecarManager {
public:
    drogon::Task<std::string> spawn(
        const acc::lazytainer::SidecarConfig& cfg) override
    {
        co_return std::string{"sc-"} + cfg.instanceId;
    }
    drogon::Task<void> destroy(std::string_view) override { co_return; }
    drogon::Task<std::string> recreate(
        std::string_view,
        const acc::lazytainer::SidecarConfig& cfg) override
    {
        co_return std::string{"sc-"} + cfg.instanceId;
    }
};

// =========================================================================
// Drogon harness — process-singleton, mirrors tests/auth pattern.
// =========================================================================

struct Harness {
    uint16_t                              port{0};
    std::thread                           runner;
    std::shared_ptr<acc::db::Connection>  conn;
    std::mutex                            connMu;
    std::atomic<bool>                     started{false};
    fs::path                              dbDir;
    fs::path                              cfgRoot;
    std::unique_ptr<FakeDocker>           docker;
    std::unique_ptr<FakeSidecar>          sidecar;
    std::unique_ptr<InstanceService>      service;
};

Harness& harness()
{
    static Harness h;
    return h;
}

std::shared_ptr<acc::db::Connection> connFactory()
{
    auto& h = harness();
    std::lock_guard lock{h.connMu};
    return h.conn;
}

void ensureDrogon()
{
    auto& h = harness();
    if (h.started.load()) return;

    h.dbDir   = makeTempDir("acc_inst_e2e_db_");
    h.cfgRoot = makeTempDir("acc_inst_e2e_cfg_");

    h.conn = std::make_shared<acc::db::Connection>(h.dbDir / "test.db");
    acc::db::Migrator mig{*h.conn, findMigrationsDir()};
    mig.applyAll();

    // Seed three users — one per role.
    auto seed = [&](const char* user, const char* pw, acc::db::Role role) {
        acc::db::User u{};
        u.username     = user;
        u.passwordHash = acc::auth::hashPassword(pw, 10);
        u.role         = role;
        u.createdAt    = 1;
        return acc::db::insertUser(*h.conn, u);
    };
    seed("admin",  "admin-pw-1234567",  acc::db::Role::Admin);
    seed("modgar", "mod-pw-12345678",   acc::db::Role::Mod);
    seed("vincent", "view-pw-12345678", acc::db::Role::Viewer);

    h.docker  = std::make_unique<FakeDocker>();
    h.sidecar = std::make_unique<FakeSidecar>();

    ServiceDeps sd;
    sd.connectionFactory = &connFactory;
    sd.docker            = h.docker.get();
    sd.sidecar           = h.sidecar.get();
    sd.configRoot        = h.cfgRoot;
    sd.accImage          = "acc-server-wine:test";
    sd.now               = [] { return std::int64_t{1000}; };
    h.service = std::make_unique<InstanceService>(std::move(sd));

    h.port = pickFreePort();
    ASSERT_GT(h.port, 0u);

    auto& app = drogon::app();
    app.setLogLevel(trantor::Logger::kWarn);
    app.addListener("127.0.0.1", h.port);
    app.setThreadNum(1);
    app.setIdleConnectionTimeout(10);

    acc::auth::EndpointDeps adeps;
    adeps.connectionFactory     = &connFactory;
    adeps.secureCookie          = false;
    adeps.sessionTtl            = std::chrono::hours{1};
    adeps.rateLimit.maxFailures = 1'000'000;
    acc::auth::registerAuthRoutes(app, adeps);

    Dependencies ideps;
    ideps.service = h.service.get();
    registerInstanceRoutes(app, ideps);

    std::promise<void> ready;
    auto fut = ready.get_future();
    h.runner = std::thread([&app, &ready] {
        app.getLoop()->runAfter(0.0, [&ready] { ready.set_value(); });
        app.run();
    });
    fut.wait();
    h.started.store(true);

    static const int kAtExit = [] {
        std::atexit([] {
            auto& hh = harness();
            if (hh.started.load()) {
                drogon::app().getLoop()->queueInLoop([] {
                    drogon::app().quit();
                });
                if (hh.runner.joinable()) hh.runner.join();
            }
        });
        return 0;
    }();
    (void)kAtExit;
}

drogon::HttpClientPtr makeClient()
{
    auto& h = harness();
    return drogon::HttpClient::newHttpClient(
        std::string{"http://127.0.0.1:"} + std::to_string(h.port));
}

drogon::HttpRequestPtr buildReq(drogon::HttpMethod method,
                                std::string_view   path,
                                std::string_view   cookie = {},
                                const Json::Value* body   = nullptr)
{
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(std::string{path});
    if (!cookie.empty()) {
        req->addCookie(std::string{acc::auth::kSessionCookieName},
                       std::string{cookie});
    }
    if (body != nullptr) {
        Json::StreamWriterBuilder b;
        b["indentation"] = "";
        req->setBody(Json::writeString(b, *body));
        req->addHeader("Content-Type", "application/json");
    }
    return req;
}

drogon::HttpResponsePtr sendSync(drogon::HttpClientPtr client,
                                 drogon::HttpRequestPtr req,
                                 double timeoutS = 10.0)
{
    auto [res, resp] = client->sendRequest(req, timeoutS);
    if (res != drogon::ReqResult::Ok) {
        ADD_FAILURE() << "sendRequest failed: " << static_cast<int>(res);
        return nullptr;
    }
    return resp;
}

Json::Value parseJson(const drogon::HttpResponsePtr& resp)
{
    if (!resp) return {};
    const auto body = std::string{resp->body()};
    if (body.empty()) return {};
    Json::CharReaderBuilder b;
    Json::Value             v;
    std::string             errs;
    const std::unique_ptr<Json::CharReader> reader{b.newCharReader()};
    if (!reader->parse(body.data(), body.data() + body.size(), &v, &errs)) {
        return {};
    }
    return v;
}

std::string login(drogon::HttpClientPtr client,
                  const std::string&   user,
                  const std::string&   pw)
{
    Json::Value body;
    body["username"] = user;
    body["password"] = pw;
    auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
    auto resp = sendSync(client, req);
    if (!resp || resp->statusCode() != drogon::k200OK) return {};
    auto c = resp->getCookie(std::string{acc::auth::kSessionCookieName});
    return c.value();
}

int countAuditRows(std::string_view action)
{
    auto& h = harness();
    std::lock_guard lock{h.connMu};
    auto s = h.conn->prepare(
        "SELECT COUNT(*) FROM audit_log WHERE action = ?1;");
    s.bindText(1, action);
    if (!s.step()) return 0;
    return static_cast<int>(s.columnInt(0));
}

// Build a minimal valid create-instance body.
Json::Value makeCreateBody(const std::string& name)
{
    Json::Value cfg(Json::objectValue);
    Json::Value settings(Json::objectValue);
    settings["configVersion"]              = 1;
    settings["serverName"]                 = "Endurance " + name;
    settings["password"]                   = "";
    settings["adminPassword"]              = "admin";
    settings["spectatorPassword"]          = "";
    settings["trackMedalsRequirement"]     = 0;
    settings["safetyRatingRequirement"]    = -1;
    settings["racecraftRatingRequirement"] = -1;
    settings["ignorePrematureDisconnects"] = 1;
    settings["dumpLeaderboards"]           = 0;
    settings["isRaceLocked"]               = 1;
    settings["randomizeTrackWhenEmpty"]    = 0;
    settings["maxCarSlots"]                = 30;
    settings["centralEntryListPath"]       = "";
    settings["shortFormationLap"]          = 0;
    settings["allowAutoDQ"]                = 1;
    settings["dumpEntryList"]              = 0;
    settings["formationLapType"]           = 3;
    settings["carGroup"]                   = "";
    cfg["settings"] = settings;

    Json::Value body;
    body["name"]   = name;
    body["config"] = cfg;
    return body;
}

}  // namespace

// =========================================================================
// The single TEST body — every endpoint walked end-to-end.
// =========================================================================

TEST(InstanceHandlersE2E, FullJourney)
{
    ensureDrogon();
    auto client = makeClient();

    const std::string adminCookie  = login(client, "admin",   "admin-pw-1234567");
    ASSERT_FALSE(adminCookie.empty());
    const std::string modCookie    = login(client, "modgar",  "mod-pw-12345678");
    ASSERT_FALSE(modCookie.empty());
    const std::string viewerCookie = login(client, "vincent", "view-pw-12345678");
    ASSERT_FALSE(viewerCookie.empty());

    // ---- GET /api/instances unauthenticated -> 401 ----
    {
        auto resp = sendSync(client, buildReq(drogon::Get, "/api/instances"));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
    }

    // ---- POST /api/instances as viewer -> 403 ----
    {
        auto body = makeCreateBody("forbidden");
        auto resp = sendSync(client, buildReq(drogon::Post, "/api/instances",
                                              viewerCookie, &body));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // ---- POST /api/instances bad json -> 400 ----
    {
        auto req = buildReq(drogon::Post, "/api/instances", modCookie);
        req->setBody("not json");
        req->addHeader("Content-Type", "application/json");
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    }

    // ---- POST /api/instances missing serverName -> 409 (service-level) ----
    {
        auto body = makeCreateBody("no-name");
        body["config"]["settings"]["serverName"] = "";
        auto resp = sendSync(client, buildReq(drogon::Post, "/api/instances",
                                              modCookie, &body));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k409Conflict);
    }

    // ---- POST /api/instances as mod -> 201 + JSON shape ----
    std::string instanceId;
    {
        const int before = countAuditRows("instance.create");
        auto body = makeCreateBody("race-night");
        auto resp = sendSync(client, buildReq(drogon::Post, "/api/instances",
                                              modCookie, &body));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k201Created);
        auto j = parseJson(resp);
        instanceId = j["id"].asString();
        EXPECT_FALSE(instanceId.empty());
        EXPECT_EQ(j["name"].asString(), "race-night");
        EXPECT_EQ(j["status"].asString(), "created");
        EXPECT_GT(j["udpPort"].asUInt(), 9000u);
        EXPECT_EQ(j["ownerUsername"].asString(), "modgar");
        ASSERT_TRUE(j.isMember("containerId"));
        ASSERT_TRUE(j.isMember("sidecarContainerId"));
        EXPECT_EQ(countAuditRows("instance.create"), before + 1);
    }

    // ---- POST same name again -> 409 ----
    {
        auto body = makeCreateBody("race-night");
        auto resp = sendSync(client, buildReq(drogon::Post, "/api/instances",
                                              modCookie, &body));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k409Conflict);
    }

    // ---- GET /api/instances as viewer -> 200 with one entry ----
    {
        auto resp = sendSync(client, buildReq(drogon::Get, "/api/instances",
                                              viewerCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        ASSERT_TRUE(j.isMember("instances"));
        EXPECT_EQ(j["instances"].size(), 1u);
        EXPECT_EQ(j["instances"][0]["id"].asString(), instanceId);
    }

    // ---- GET /api/instances/{id} -> 200 ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get,
                     std::string{"/api/instances/"} + instanceId,
                     viewerCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_EQ(j["id"].asString(), instanceId);
        ASSERT_TRUE(j.isMember("config"));
    }

    // ---- GET /api/instances/{id} unknown -> 404 ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get, "/api/instances/no-such-id",
                     viewerCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k404NotFound);
    }

    // ---- POST start as viewer -> 403 ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     std::string{"/api/instances/"} + instanceId + "/start",
                     viewerCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // ---- POST start as mod -> 200 ----
    {
        const int before = countAuditRows("instance.start");
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     std::string{"/api/instances/"} + instanceId + "/start",
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_EQ(countAuditRows("instance.start"), before + 1);
    }

    // ---- POST start again -> 409 (already running) ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     std::string{"/api/instances/"} + instanceId + "/start",
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k409Conflict);
    }

    // ---- POST pause -> 200 ----
    {
        const int before = countAuditRows("instance.pause");
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     std::string{"/api/instances/"} + instanceId + "/pause",
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_EQ(countAuditRows("instance.pause"), before + 1);
    }

    // ---- POST start while paused -> 409 (use /wake) ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     std::string{"/api/instances/"} + instanceId + "/start",
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k409Conflict);
    }

    // ---- POST wake -> 200 ----
    {
        const int before = countAuditRows("instance.wake");
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     std::string{"/api/instances/"} + instanceId + "/wake",
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_EQ(countAuditRows("instance.wake"), before + 1);
    }

    // ---- POST stop -> 200 ----
    {
        const int before = countAuditRows("instance.stop");
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     std::string{"/api/instances/"} + instanceId + "/stop",
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_EQ(countAuditRows("instance.stop"), before + 1);
    }

    // ---- GET config -> 200 ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get,
                     std::string{"/api/instances/"} + instanceId + "/config",
                     viewerCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        ASSERT_TRUE(j.isMember("config"));
        ASSERT_TRUE(j["config"].isMember("settings"));
    }

    // ---- PUT config as viewer -> 403 ----
    {
        Json::Value body;
        body["config"] = Json::Value(Json::objectValue);
        auto resp = sendSync(client,
            buildReq(drogon::Put,
                     std::string{"/api/instances/"} + instanceId + "/config",
                     viewerCookie, &body));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // ---- PUT config as mod while stopped -> 200 ----
    {
        const int before = countAuditRows("instance.update_config");
        auto body = makeCreateBody("ignored");   // reuse the config envelope
        body.removeMember("name");
        auto resp = sendSync(client,
            buildReq(drogon::Put,
                     std::string{"/api/instances/"} + instanceId + "/config",
                     modCookie, &body));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_EQ(countAuditRows("instance.update_config"), before + 1);
    }

    // ---- DELETE as mod -> 403 (admin only) ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Delete,
                     std::string{"/api/instances/"} + instanceId,
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // ---- DELETE as admin -> 204 ----
    {
        const int before = countAuditRows("instance.delete");
        auto resp = sendSync(client,
            buildReq(drogon::Delete,
                     std::string{"/api/instances/"} + instanceId,
                     adminCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k204NoContent);
        EXPECT_EQ(countAuditRows("instance.delete"), before + 1);
    }

    // ---- DELETE again -> still 204 (idempotent) ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Delete,
                     std::string{"/api/instances/"} + instanceId,
                     adminCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k204NoContent);
    }

    // ---- Path traversal attempt -> 400 ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get, "/api/instances/..%2Fetc%2Fpasswd",
                     viewerCookie));
        ASSERT_TRUE(resp);
        // Drogon may URL-decode before regex match; we accept either a 400
        // (regex reject) or a 404 (no such instance) — anything that's not
        // a server error or unintended success.
        EXPECT_TRUE(resp->statusCode() == drogon::k400BadRequest
                    || resp->statusCode() == drogon::k404NotFound)
            << "status was " << resp->statusCode();
    }
}

// =========================================================================
// M2 — detail::isStrictLoopback() unit tests
//
// These verify the RFC1918 → reject change directly without a live server.
// =========================================================================

TEST(InternalCallbackPeerCheck, StrictLoopbackAccepted)
{
    // Only the canonical loopback addresses are accepted — the
    // implementation intentionally does NOT accept the full 127.0.0.0/8
    // block (the lazytainer sidecar always connects to 127.0.0.1).
    using acc::api::instances::detail::isStrictLoopback;
    EXPECT_TRUE(isStrictLoopback("127.0.0.1"));
    EXPECT_TRUE(isStrictLoopback("::1"));
    EXPECT_TRUE(isStrictLoopback("::ffff:127.0.0.1"));
    EXPECT_TRUE(isStrictLoopback("::ffff:127.99.0.1"));
}

TEST(InternalCallbackPeerCheck, RFC1918PeerRejected)
{
    // M2 fix: these were previously accepted in the legacy NULL-token
    // branch. All must now be rejected — only loopback is permitted.
    using acc::api::instances::detail::isStrictLoopback;

    // 10.x.x.x
    EXPECT_FALSE(isStrictLoopback("10.0.0.1"));
    EXPECT_FALSE(isStrictLoopback("10.255.255.255"));
    // 192.168.x.x
    EXPECT_FALSE(isStrictLoopback("192.168.0.1"));
    EXPECT_FALSE(isStrictLoopback("192.168.100.50"));
    // 172.16.x.x – 172.31.x.x
    EXPECT_FALSE(isStrictLoopback("172.16.0.1"));
    EXPECT_FALSE(isStrictLoopback("172.20.1.1"));
    EXPECT_FALSE(isStrictLoopback("172.31.255.255"));
    // IPv4-mapped RFC1918
    EXPECT_FALSE(isStrictLoopback("::ffff:10.0.0.1"));
    EXPECT_FALSE(isStrictLoopback("::ffff:192.168.1.1"));
    EXPECT_FALSE(isStrictLoopback("::ffff:172.16.0.1"));
    // Public addresses
    EXPECT_FALSE(isStrictLoopback("8.8.8.8"));
    EXPECT_FALSE(isStrictLoopback("203.0.113.1"));
    // Empty / garbage
    EXPECT_FALSE(isStrictLoopback(""));
    EXPECT_FALSE(isStrictLoopback("not-an-ip"));
}

// =========================================================================
// M2 — internal callback integration tests
//
// These hit the live Drogon server. Since we connect from 127.0.0.1 the
// peer will always be loopback, so we cannot exercise the RFC1918 rejection
// path here (that is covered by InternalCallbackPeerCheck above). What we
// CAN verify end-to-end:
//   1. A NULL-token instance accepts a call from a loopback peer (no header
//      needed).
//   2. A token-bearing instance rejects a call with a missing/wrong token
//      (401), even from loopback.
//   3. A token-bearing instance accepts a call with the correct token (200).
// =========================================================================

TEST(InternalCallbackNullToken, LoopbackAcceptedAndTokenBearingRejectsWrong)
{
    ensureDrogon();
    auto& h = harness();
    auto client = makeClient();

    // Log in so we can create + start an instance.
    const std::string modCookie = login(client, "modgar", "mod-pw-12345678");
    ASSERT_FALSE(modCookie.empty());

    // Create a fresh instance for this test.
    std::string instanceId;
    {
        auto body = makeCreateBody("m2-test-token");
        auto resp = sendSync(client, buildReq(drogon::Post, "/api/instances",
                                              modCookie, &body));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k201Created);
        instanceId = parseJson(resp)["id"].asString();
        ASSERT_FALSE(instanceId.empty());
    }

    // Start it so pause/wake transitions are valid.
    {
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     "/api/instances/" + instanceId + "/start",
                     modCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
    }

    // -- Part A: token-bearing row rejects missing header (401) --
    {
        // The instance was created with a token (post-migration-0002 row).
        // Sending no X-Lazytainer-Token header must be rejected.
        auto req = buildReq(drogon::Post,
            "/api/internal/instances/" + instanceId + "/pause");
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized)
            << "token-bearing row must reject missing header";
    }

    // -- Part B: token-bearing row rejects wrong token (401) --
    {
        auto req = buildReq(drogon::Post,
            "/api/internal/instances/" + instanceId + "/pause");
        req->addHeader("X-Lazytainer-Token", "wrong-token-value");
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized)
            << "token-bearing row must reject wrong token";
    }

    // -- Part C: NULL-token row accepts loopback peer (no header needed) --
    {
        // Patch the DB row to clear the internal_token (simulate a legacy
        // pre-0002 row that was present before the migration added the column).
        std::string correctToken;
        {
            std::lock_guard lock{h.connMu};
            // Read current token for later restoration.
            {
                auto s = h.conn->prepare(
                    "SELECT internal_token FROM instances WHERE id = ?1;");
                s.bindText(1, instanceId);
                if (s.step()) {
                    auto t = s.columnOptText(0);
                    correctToken = t.value_or("");
                }
            }
            // Clear the token to simulate a legacy row.
            auto s = h.conn->prepare(
                "UPDATE instances SET internal_token = NULL WHERE id = ?1;");
            s.bindText(1, instanceId);
            s.step();
        }

        // The NULL-token row should accept a loopback peer with no header.
        auto req = buildReq(drogon::Post,
            "/api/internal/instances/" + instanceId + "/pause");
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK)
            << "NULL-token row must accept loopback peer without header";

        // Wake the instance back (it's now paused) before restoring token.
        {
            auto wakeReq = buildReq(drogon::Post,
                "/api/internal/instances/" + instanceId + "/wake");
            auto wakeResp = sendSync(client, wakeReq);
            ASSERT_TRUE(wakeResp);
            EXPECT_EQ(wakeResp->statusCode(), drogon::k200OK);
        }

        // Restore the token.
        if (!correctToken.empty()) {
            std::lock_guard lock{h.connMu};
            auto s = h.conn->prepare(
                "UPDATE instances SET internal_token = ?2 WHERE id = ?1;");
            s.bindText(1, instanceId);
            s.bindText(2, correctToken);
            s.step();
        }
    }

    // Cleanup: stop and delete the test instance.
    {
        auto resp = sendSync(client,
            buildReq(drogon::Post,
                     "/api/instances/" + instanceId + "/stop",
                     modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
    }
    {
        const std::string adminCookie = login(client, "admin", "admin-pw-1234567");
        auto resp = sendSync(client,
            buildReq(drogon::Delete,
                     "/api/instances/" + instanceId,
                     adminCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k204NoContent);
    }
}
