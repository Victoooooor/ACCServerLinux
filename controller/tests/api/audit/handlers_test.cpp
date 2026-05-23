// SPDX-License-Identifier: Apache-2.0
//
// Tests for /api/audit:
//   * Repository-layer unit tests for findAudit / countAudit (filter,
//     pagination, total count) — no HTTP server needed.
//   * One end-to-end Drogon-in-process TEST() that walks the cookie auth
//     path, exercises RBAC, then asserts the JSON shape the SPA expects.
//
// Modelled directly on tests/api/instances/handlers_test.cpp — same
// harness shape (process-singleton Drogon, atexit teardown, per-test
// temp DB).

#include "api/audit/dto.hpp"
#include "api/audit/handlers.hpp"

#include "auth/endpoints.hpp"
#include "auth/middleware.hpp"
#include "auth/password.hpp"
#include "auth/session.hpp"

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/audit_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include <drogon/Cookie.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/utils/coroutine.h>

#include <gtest/gtest.h>
#include <json/reader.h>
#include <json/value.h>
#include <json/writer.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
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
using namespace acc::api::audit;

// =========================================================================
// Helpers — adapted from tests/api/instances/handlers_test.cpp.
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
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;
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

// Open a fresh sqlite DB + apply migrations + seed three users (admin,
// mod, viewer). Returns the connection + the three user ids for the
// caller to refer to when generating audit rows.
struct DbFixture {
    fs::path                              dbDir;
    std::shared_ptr<acc::db::Connection>  conn;
    int64_t                               adminId{0};
    int64_t                               modId{0};
    int64_t                               viewerId{0};
};

DbFixture makeDb()
{
    DbFixture f;
    f.dbDir = makeTempDir("acc_audit_e2e_db_");
    f.conn  = std::make_shared<acc::db::Connection>(f.dbDir / "test.db");
    acc::db::Migrator mig{*f.conn, findMigrationsDir()};
    mig.applyAll();

    auto seed = [&](const char* user, const char* pw, acc::db::Role role) {
        acc::db::User u{};
        u.username     = user;
        u.passwordHash = acc::auth::hashPassword(pw, 10);
        u.role         = role;
        u.createdAt    = 1;
        return acc::db::insertUser(*f.conn, u);
    };
    f.adminId  = seed("admin",   "admin-pw-1234567",  acc::db::Role::Admin);
    f.modId    = seed("modgar",  "mod-pw-12345678",   acc::db::Role::Mod);
    f.viewerId = seed("vincent", "view-pw-12345678",  acc::db::Role::Viewer);
    return f;
}

// Insert 50 mixed audit rows. We split them across:
//   * 25 "instance.create" by modId, resource "instance:N"
//   * 15 "instance.start"  by modId, resource "instance:N"
//   * 10 "login.success"   by adminId, no resource
// Timestamps strictly increasing so DESC ordering is deterministic.
void seedAuditRows(acc::db::Connection& c, const DbFixture& f)
{
    int64_t ts = 1'000;
    for (int i = 0; i < 25; ++i) {
        acc::db::AuditEntry e{};
        e.userId   = f.modId;
        e.action   = "instance.create";
        e.resource = std::string{"instance:"} + std::to_string(i);
        e.ip       = std::string{"10.0.0.1"};
        e.ts       = ts++;
        Json::Value det;
        det["seq"] = i;
        e.details  = det;
        acc::db::insertAudit(c, e);
    }
    for (int i = 0; i < 15; ++i) {
        acc::db::AuditEntry e{};
        e.userId   = f.modId;
        e.action   = "instance.start";
        e.resource = std::string{"instance:"} + std::to_string(i);
        e.ts       = ts++;
        acc::db::insertAudit(c, e);
    }
    for (int i = 0; i < 10; ++i) {
        acc::db::AuditEntry e{};
        e.userId = f.adminId;
        e.action = "login.success";
        e.ts     = ts++;
        acc::db::insertAudit(c, e);
    }
}

// =========================================================================
// Drogon harness — process-singleton.
// =========================================================================

struct Harness {
    uint16_t                              port{0};
    std::thread                           runner;
    std::shared_ptr<acc::db::Connection>  conn;
    std::mutex                            connMu;
    std::atomic<bool>                     started{false};
    DbFixture                             db;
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

    h.db   = makeDb();
    h.conn = h.db.conn;
    seedAuditRows(*h.conn, h.db);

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

    registerAuditRoutes(app, Dependencies{});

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
                  const std::string&    user,
                  const std::string&    pw)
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

}  // namespace

// =========================================================================
// Repository-layer tests — pure SQL, no HTTP.
// =========================================================================

TEST(AuditRepoFilter, FilterByAction)
{
    auto f = makeDb();
    seedAuditRows(*f.conn, f);

    auto rows = acc::db::findAudit(*f.conn,
        std::optional<std::string>{"instance.create"},
        std::nullopt, std::nullopt, /*limit=*/200, /*offset=*/0);
    EXPECT_EQ(rows.size(), 25u);
    for (const auto& r : rows) {
        EXPECT_EQ(r.action, "instance.create");
    }
    EXPECT_EQ(acc::db::countAudit(*f.conn,
                  std::optional<std::string>{"instance.create"},
                  std::nullopt, std::nullopt),
              int64_t{25});
}

TEST(AuditRepoFilter, FilterByUserId)
{
    auto f = makeDb();
    seedAuditRows(*f.conn, f);

    auto rows = acc::db::findAudit(*f.conn,
        std::nullopt,
        std::optional<int64_t>{f.adminId},
        std::nullopt, /*limit=*/200, /*offset=*/0);
    EXPECT_EQ(rows.size(), 10u);
    for (const auto& r : rows) {
        ASSERT_TRUE(r.userId.has_value());
        EXPECT_EQ(*r.userId, f.adminId);
        EXPECT_EQ(r.action, "login.success");
    }
    EXPECT_EQ(acc::db::countAudit(*f.conn, std::nullopt,
                  std::optional<int64_t>{f.adminId}, std::nullopt),
              int64_t{10});
}

TEST(AuditRepoFilter, FilterByResource)
{
    auto f = makeDb();
    seedAuditRows(*f.conn, f);

    // Exact match: "instance:7" was used by both create + start, so two rows.
    auto rows = acc::db::findAudit(*f.conn,
        std::nullopt, std::nullopt,
        std::optional<std::string>{"instance:7"},
        /*limit=*/200, /*offset=*/0);
    EXPECT_EQ(rows.size(), 2u);
    for (const auto& r : rows) {
        ASSERT_TRUE(r.resource.has_value());
        EXPECT_EQ(*r.resource, "instance:7");
    }
    EXPECT_EQ(acc::db::countAudit(*f.conn, std::nullopt, std::nullopt,
                  std::optional<std::string>{"instance:7"}),
              int64_t{2});
}

TEST(AuditRepoFilter, FilterCombined)
{
    auto f = makeDb();
    seedAuditRows(*f.conn, f);

    // mod's create-action against instance:3 — exactly one row.
    auto rows = acc::db::findAudit(*f.conn,
        std::optional<std::string>{"instance.create"},
        std::optional<int64_t>{f.modId},
        std::optional<std::string>{"instance:3"},
        /*limit=*/200, /*offset=*/0);
    EXPECT_EQ(rows.size(), 1u);
    EXPECT_EQ(acc::db::countAudit(*f.conn,
                  std::optional<std::string>{"instance.create"},
                  std::optional<int64_t>{f.modId},
                  std::optional<std::string>{"instance:3"}),
              int64_t{1});
}

TEST(AuditRepoFilter, Pagination)
{
    auto f = makeDb();
    seedAuditRows(*f.conn, f);

    // Total rows = 50. limit=10 + offset=0 should give the first 10
    // most-recent (which are the 10 login.success rows we inserted last).
    auto page1 = acc::db::findAudit(*f.conn,
        std::nullopt, std::nullopt, std::nullopt, /*limit=*/10, /*offset=*/0);
    EXPECT_EQ(page1.size(), 10u);
    for (const auto& r : page1) {
        EXPECT_EQ(r.action, "login.success");
    }

    // offset=10 -> the 15 instance.start rows, then 25 create rows.
    auto page2 = acc::db::findAudit(*f.conn,
        std::nullopt, std::nullopt, std::nullopt, /*limit=*/10, /*offset=*/10);
    EXPECT_EQ(page2.size(), 10u);
    for (const auto& r : page2) {
        EXPECT_EQ(r.action, "instance.start");
    }

    // offset past the end -> empty result, but unfiltered count unchanged.
    auto pageEnd = acc::db::findAudit(*f.conn,
        std::nullopt, std::nullopt, std::nullopt, /*limit=*/10, /*offset=*/500);
    EXPECT_TRUE(pageEnd.empty());

    EXPECT_EQ(acc::db::countAudit(*f.conn,
                  std::nullopt, std::nullopt, std::nullopt),
              int64_t{50});
}

// =========================================================================
// End-to-end Drogon test.
// =========================================================================

TEST(AuditHandlersE2E, FullJourney)
{
    ensureDrogon();
    auto client = makeClient();

    const std::string adminCookie  = login(client, "admin",   "admin-pw-1234567");
    ASSERT_FALSE(adminCookie.empty());
    const std::string modCookie    = login(client, "modgar",  "mod-pw-12345678");
    ASSERT_FALSE(modCookie.empty());
    const std::string viewerCookie = login(client, "vincent", "view-pw-12345678");
    ASSERT_FALSE(viewerCookie.empty());

    // ---- unauthenticated -> 401 ----
    {
        auto resp = sendSync(client, buildReq(drogon::Get, "/api/audit"));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
    }

    // ---- viewer -> 403 ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get, "/api/audit", viewerCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // ---- mod -> 403 (admin-only per architecture.md) ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get, "/api/audit", modCookie));
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // ---- admin, no filter -> default page (20 rows, total 50) ----
    // Plus a `+ 3` for the three login.success audit rows the auth handler
    // itself inserted when we logged in three users above. The audit
    // endpoint deliberately does NOT log itself, so this number is stable
    // across re-runs of the assertion within one TEST.
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get, "/api/audit", adminCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        ASSERT_TRUE(j.isMember("entries"));
        ASSERT_TRUE(j.isMember("total"));
        EXPECT_TRUE(j["entries"].isArray());
        EXPECT_EQ(j["entries"].size(), 20u);     // default limit
        EXPECT_GE(j["total"].asInt64(), int64_t{50});

        // Spot-check row shape — every key from the wire contract present.
        const auto& row = j["entries"][0];
        ASSERT_TRUE(row.isMember("id"));
        ASSERT_TRUE(row.isMember("userId"));
        ASSERT_TRUE(row.isMember("username"));
        ASSERT_TRUE(row.isMember("action"));
        ASSERT_TRUE(row.isMember("resource"));
        ASSERT_TRUE(row.isMember("ip"));
        ASSERT_TRUE(row.isMember("ts"));
        ASSERT_TRUE(row.isMember("details"));
    }

    // ---- admin, filter action=instance.create -> 20 rows (capped), total 25 ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get,
                     "/api/audit?action=instance.create",
                     adminCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_EQ(j["total"].asInt64(), int64_t{25});
        EXPECT_EQ(j["entries"].size(), 20u);
        for (const auto& e : j["entries"]) {
            EXPECT_EQ(e["action"].asString(), "instance.create");
            // username JOIN populated for non-null user_id.
            EXPECT_EQ(e["username"].asString(), "modgar");
        }
    }

    // ---- admin, filter resource=instance:7 -> 2 rows (create + start) ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get,
                     "/api/audit?resource=instance:7",
                     adminCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_EQ(j["total"].asInt64(), int64_t{2});
        EXPECT_EQ(j["entries"].size(), 2u);
    }

    // ---- admin, pagination ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get,
                     "/api/audit?limit=5&offset=10",
                     adminCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_EQ(j["entries"].size(), 5u);
    }

    // ---- admin, limit clamp (request 500 -> served 200) ----
    {
        auto resp = sendSync(client,
            buildReq(drogon::Get,
                     "/api/audit?limit=500",
                     adminCookie));
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        // 50 seeded rows + 3 login.success from this TEST's logins.
        // We bound entries to <= kMaxLimit (200) and >= 50.
        EXPECT_LE(j["entries"].size(), 200u);
        EXPECT_GE(j["entries"].size(), 50u);
    }

    // ---- admin, audit-reads are NOT themselves audited ----
    {
        // Snapshot login.success count, hit /api/audit several times, then
        // confirm no new "audit.list" rows materialised.
        auto snapshot = [&]() {
            std::lock_guard lock{harness().connMu};
            auto s = harness().conn->prepare(
                "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'audit.%';");
            if (!s.step()) return int64_t{0};
            return s.columnInt(0);
        };
        const auto before = snapshot();
        for (int i = 0; i < 3; ++i) {
            auto resp = sendSync(client,
                buildReq(drogon::Get, "/api/audit", adminCookie));
            ASSERT_TRUE(resp);
            ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        }
        EXPECT_EQ(snapshot(), before);
    }
}
