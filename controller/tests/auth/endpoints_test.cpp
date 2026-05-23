// SPDX-License-Identifier: Apache-2.0
//
// Integration-style tests for the /api/* auth endpoints.
//
// Approach: spin up a real Drogon application on a high port on a
// background thread, then drive real HTTP requests against it via
// Drogon's own HttpClient. Asserts the wire behaviour (status, JSON body
// shape, cookie attributes, audit-row presence) — which is the entire
// point of an integration test for this layer.
//
// Single-instance constraint: Drogon's HttpAppFramework is a *process-
// wide singleton*. run()/quit() is documented to be supported once per
// process across the versions we target. Multiple TEST() blocks would
// each need their own framework instance, which we can't have. So we
// fold every endpoint check into a single TEST(AuthEndpointsE2E, ...)
// body — each test "case" is a sub-scope with its own assertions.
// gtest discovery still surfaces the one test, but the assertion-level
// granularity inside it preserves debuggability (each fail prints its
// own line + location).

#include "auth/endpoints.hpp"
#include "auth/middleware.hpp"
#include "auth/session.hpp"
#include "auth/totp.hpp"

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/audit_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include "auth/password.hpp"

#include <liboath/oath.h>

#include <drogon/Cookie.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>

#include <gtest/gtest.h>
#include <json/value.h>
#include <json/writer.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

// POSIX bits used by pickFreePort().
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

// ---------- migration discovery (shared helper) -------------------------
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

fs::path makeTempDb()
{
    std::random_device rd;
    std::mt19937       rng(rd());
    auto dir = fs::temp_directory_path()
             / ("acc_auth_e2e_" + std::to_string(rng()) + "_"
                + std::to_string(::getpid()));
    fs::create_directories(dir);
    return dir / "test.db";
}

// Build a request to <path> with optional cookie + JSON body.
drogon::HttpRequestPtr buildReq(drogon::HttpMethod    method,
                                std::string_view      path,
                                std::string_view      cookieVal      = {},
                                const Json::Value*    jsonBody       = nullptr)
{
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(std::string{path});
    if (!cookieVal.empty()) {
        req->addCookie(std::string{acc::auth::kSessionCookieName},
                       std::string{cookieVal});
    }
    if (jsonBody != nullptr) {
        Json::StreamWriterBuilder b;
        b["indentation"] = "";
        req->setBody(Json::writeString(b, *jsonBody));
        req->addHeader("Content-Type", "application/json");
    }
    return req;
}

// Sync wrapper around HttpClient::sendRequest. Returns the response or
// FAILs (gtest macro) if the transport failed.
drogon::HttpResponsePtr sendSync(drogon::HttpClientPtr      client,
                                 drogon::HttpRequestPtr     req,
                                 double                     timeoutS = 5.0)
{
    auto [res, resp] = client->sendRequest(req, timeoutS);
    if (res != drogon::ReqResult::Ok) {
        ADD_FAILURE() << "sendRequest failed with ReqResult="
                      << static_cast<int>(res);
        return nullptr;
    }
    return resp;
}

// Pull the "acc_controller_session" cookie value out of a Set-Cookie
// in the response. Returns empty string if absent. Drogon stores parsed
// response cookies in a map keyed by name.
std::string extractSessionCookie(const drogon::HttpResponsePtr& resp)
{
    if (!resp) return {};
    const auto& c = resp->getCookie(std::string{acc::auth::kSessionCookieName});
    return c.value();
}

// Parse a JSON response body. Returns null Value on parse failure.
//
// We deliberately parse the raw body rather than rely on Drogon's
// getJsonObject(): the latter caches a parse-on-demand and the result
// has been observed to lag behind body() for short responses in flaky
// timing edges (manifests as missing fields under load). Parsing from
// body() ourselves is cheap and removes that race.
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

// ---------- Drogon harness ---------------------------------------------
//
// A process-singleton wrapper: starts the framework once on first call,
// returns the listening port, and registers a teardown via std::atexit
// to call app().quit().
struct DrogonHarness {
    uint16_t                   port{0};
    std::thread                runner;
    std::shared_ptr<acc::db::Connection> sharedConn;  // shared with handlers
    std::mutex                 connMu;                 // protects sharedConn
    std::atomic<bool>          started{false};
    fs::path                   dbPath;
    std::function<int64_t()>   clock = acc::auth::realtimeClock();
};

DrogonHarness& harness()
{
    static DrogonHarness h;
    return h;
}

// Connection factory used by the auth subsystem in tests. Because all
// our handlers run on the same Drogon event loop, we serialise access
// to a single sqlite connection via the harness mutex; this matches the
// "one connection per thread" guidance and keeps the test deterministic.
std::shared_ptr<acc::db::Connection> testConnFactory()
{
    auto& h = harness();
    std::lock_guard lock{h.connMu};
    return h.sharedConn;
}

// Find a free localhost port by binding ephemeral and reading the assigned
// number, then closing. Race-y in principle (another process could grab
// the port before Drogon binds), but reliable enough for an ephemeral
// CI test on a high range.
uint16_t pickFreePort()
{
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;   // OS picks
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

void ensureDrogonStarted()
{
    auto& h = harness();
    if (h.started.load()) return;

    h.dbPath = makeTempDb();
    h.sharedConn = std::make_shared<acc::db::Connection>(h.dbPath);
    acc::db::Migrator mig{*h.sharedConn, findMigrationsDir()};
    mig.applyAll();

    // Seed an admin user we can log in as.
    {
        acc::db::User admin{};
        admin.username     = "admin";
        admin.passwordHash = acc::auth::hashPassword("admin-pw-1234567", 10);
        admin.role         = acc::db::Role::Admin;
        admin.createdAt    = 1;
        acc::db::insertUser(*h.sharedConn, admin);
    }
    // ... and a viewer.
    {
        acc::db::User v{};
        v.username     = "vincent";
        v.passwordHash = acc::auth::hashPassword("viewer-pw-1234567", 10);
        v.role         = acc::db::Role::Viewer;
        v.createdAt    = 1;
        acc::db::insertUser(*h.sharedConn, v);
    }

    h.port = pickFreePort();
    ASSERT_GT(h.port, 0u) << "could not pick a free port for Drogon harness";

    // Configure endpoints. secureCookie=false so the cookie is delivered
    // over plain HTTP in this test (HttpClient is talking to 127.0.0.1).
    acc::auth::EndpointDeps deps;
    deps.connectionFactory   = &testConnFactory;
    deps.secureCookie        = false;
    deps.sessionTtl          = std::chrono::hours{1};
    deps.rateLimit.maxFailures = 1'000'000;   // effectively disabled for the bulk of tests

    auto& app = drogon::app();
    app.setLogLevel(trantor::Logger::kWarn);
    app.addListener("127.0.0.1", h.port);
    app.setThreadNum(1);
    app.setIdleConnectionTimeout(10);
    acc::auth::registerAuthRoutes(app, deps);

    std::promise<void> readyProm;
    auto readyFut = readyProm.get_future();
    h.runner = std::thread([&app, &readyProm]() {
        app.getLoop()->runAfter(0.0, [&readyProm]() {
            readyProm.set_value();
        });
        app.run();
    });
    readyFut.wait();
    h.started.store(true);

    // Best-effort shutdown registered once.
    static const int kRegisterAtexit = [] {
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
    (void)kRegisterAtexit;
}

drogon::HttpClientPtr makeClient()
{
    auto& h = harness();
    return drogon::HttpClient::newHttpClient(
        std::string{"http://127.0.0.1:"} + std::to_string(h.port));
}

// ---------- audit-row introspection -------------------------------------

int countAuditRows(std::string_view action)
{
    auto& h = harness();
    std::lock_guard lock{h.connMu};
    constexpr std::string_view kSql =
        "SELECT COUNT(*) FROM audit_log WHERE action = ?1;";
    auto s = h.sharedConn->prepare(kSql);
    s.bindText(1, action);
    if (!s.step()) return 0;
    return static_cast<int>(s.columnInt(0));
}

int countSessions()
{
    auto& h = harness();
    std::lock_guard lock{h.connMu};
    auto s = h.sharedConn->prepare("SELECT COUNT(*) FROM sessions;");
    if (!s.step()) return 0;
    return static_cast<int>(s.columnInt(0));
}

// Compute a 6-digit TOTP for `base32Secret` at the current wall-clock
// time. Used by the TOTP-login subcases below to drive the verify path
// the same way a real authenticator app would.
std::string makeCurrentTotp(const std::string& base32Secret)
{
    (void)oath_init();
    char*  raw    = nullptr;
    size_t rawLen = 0;
    EXPECT_EQ(
        oath_base32_decode(base32Secret.data(), base32Secret.size(),
                           &raw, &rawLen),
        OATH_OK);
    char codeBuf[7] = {};
    const time_t now = static_cast<time_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    const int rc = oath_totp_generate(raw, rawLen, now,
                                      /*step=*/30, /*offset=*/0,
                                      /*digits=*/6, codeBuf);
    EXPECT_EQ(rc, OATH_OK);
    ::free(raw);
    return std::string{codeBuf};
}

}  // namespace

// =========================================================================
// Single-instance Drogon E2E: every sub-case below shares the same
// running framework + DB. Order within the TEST matters (the seeded
// "alice" user is created by one sub-case and reused by later ones).
// =========================================================================

TEST(AuthEndpointsE2E, FullJourney)
{
    ensureDrogonStarted();
    auto client = makeClient();

    // -------- /api/login : missing body -> 400 --------
    {
        auto req  = buildReq(drogon::Post, "/api/login");
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    }

    // -------- /api/login : wrong password -> 401 + login.failed audit --------
    {
        const int before = countAuditRows("login.failed");
        Json::Value body;
        body["username"] = "admin";
        body["password"] = "WRONG";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
        EXPECT_EQ(countAuditRows("login.failed"), before + 1);
        EXPECT_TRUE(extractSessionCookie(resp).empty());
    }

    // -------- /api/login : unknown user also 401 + audit --------
    {
        const int before = countAuditRows("login.failed");
        Json::Value body;
        body["username"] = "nonesuch";
        body["password"] = "whatever-1234";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
        EXPECT_EQ(countAuditRows("login.failed"), before + 1);
    }

    // -------- /api/login : success -> 200 + cookie + login.success audit --------
    std::string adminCookie;
    {
        const int before = countAuditRows("login.success");
        const int beforeSess = countSessions();
        Json::Value body;
        body["username"] = "admin";
        body["password"] = "admin-pw-1234567";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        adminCookie = extractSessionCookie(resp);
        EXPECT_EQ(adminCookie.size(), 64u);
        EXPECT_EQ(countAuditRows("login.success"), before + 1);
        EXPECT_EQ(countSessions(), beforeSess + 1);
        // Verify cookie attributes per security requirements.
        auto c = resp->getCookie(std::string{acc::auth::kSessionCookieName});
        EXPECT_TRUE(c.isHttpOnly());
        EXPECT_EQ(c.sameSite(), drogon::Cookie::SameSite::kStrict);
        EXPECT_EQ(c.path(), "/");
    }

    // -------- /api/me : without cookie -> 401 --------
    {
        auto req  = buildReq(drogon::Get, "/api/me");
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
    }

    // -------- /api/me : with cookie -> 200 + admin user JSON --------
    {
        auto req  = buildReq(drogon::Get, "/api/me", adminCookie);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_EQ(j["username"].asString(), "admin");
        EXPECT_EQ(j["role"].asString(), "admin");
        EXPECT_FALSE(j["totpEnabled"].asBool());
    }

    // -------- POST /api/users : admin creates a mod --------
    int64_t newUserId = 0;
    {
        const int before = countAuditRows("user.create");
        Json::Value body;
        body["username"] = "bob";
        body["password"] = "bob-password-1234";
        body["role"]     = "mod";
        auto req  = buildReq(drogon::Post, "/api/users", adminCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k201Created);
        auto j = parseJson(resp);
        newUserId = j["id"].asInt64();
        EXPECT_GT(newUserId, 0);
        EXPECT_EQ(j["role"].asString(), "mod");
        EXPECT_EQ(countAuditRows("user.create"), before + 1);
    }

    // -------- POST /api/users : admin tries to create dup user -> 409 --------
    {
        Json::Value body;
        body["username"] = "bob";
        body["password"] = "another-password-32";
        body["role"]     = "viewer";
        auto req  = buildReq(drogon::Post, "/api/users", adminCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k409Conflict);
    }

    // -------- POST /api/users : short password rejected with 400 --------
    {
        Json::Value body;
        body["username"] = "tiny";
        body["password"] = "short";
        body["role"]     = "viewer";
        auto req  = buildReq(drogon::Post, "/api/users", adminCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    }

    // -------- POST /api/users : viewer not admin -> 403 --------
    std::string viewerCookie;
    {
        Json::Value body;
        body["username"] = "vincent";
        body["password"] = "viewer-pw-1234567";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        viewerCookie = extractSessionCookie(resp);
        ASSERT_FALSE(viewerCookie.empty());
    }
    {
        Json::Value body;
        body["username"] = "noway";
        body["password"] = "noway-password-1234";
        body["role"]     = "admin";
        auto req  = buildReq(drogon::Post, "/api/users", viewerCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // -------- GET /api/users : admin lists --------
    {
        auto req  = buildReq(drogon::Get, "/api/users", adminCookie);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        ASSERT_TRUE(j.isMember("users"));
        EXPECT_GE(j["users"].size(), 3u);  // admin, vincent, bob
    }

    // -------- POST /api/users/{id}/password : self change works --------
    {
        // bob changes own password
        // first log bob in
        Json::Value body;
        body["username"] = "bob";
        body["password"] = "bob-password-1234";
        auto reqL  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto respL = sendSync(client, reqL);
        ASSERT_EQ(respL->statusCode(), drogon::k200OK);
        const std::string bobCookie = extractSessionCookie(respL);
        ASSERT_FALSE(bobCookie.empty());

        Json::Value pwBody;
        pwBody["password"] = "bob-new-password-9999";
        auto req  = buildReq(drogon::Post,
                             std::string{"/api/users/"} + std::to_string(newUserId)
                             + "/password",
                             bobCookie, &pwBody);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);

        // Bob's old session is now revoked.
        auto req2 = buildReq(drogon::Get, "/api/me", bobCookie);
        auto resp2 = sendSync(client, req2);
        EXPECT_EQ(resp2->statusCode(), drogon::k401Unauthorized);
    }

    // -------- POST /api/users/{id}/password : other user's password as non-admin --------
    {
        // viewer 'vincent' tries to change admin's password
        Json::Value pwBody;
        pwBody["password"] = "haha-pwn3d-1234567";
        auto req  = buildReq(drogon::Post, "/api/users/1/password",
                             viewerCookie, &pwBody);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    }

    // -------- POST /api/users/{id}/role : admin promotes viewer --------
    int64_t vincentId = 0;
    {
        // Fetch users list, find vincent.
        auto req  = buildReq(drogon::Get, "/api/users", adminCookie);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        // NOTE: must bind the parsed JSON to a named local — `for(:
        // parseJson(resp)["users"])` would dangle (operator[] returns a
        // reference *into* the temporary, which is destroyed before the
        // loop begins — see the helper's comment block above).
        const auto j = parseJson(resp);
        for (const auto& u : j["users"]) {
            if (u["username"].asString() == "vincent") {
                vincentId = u["id"].asInt64();
                break;
            }
        }
        ASSERT_GT(vincentId, 0);

        Json::Value body;
        body["role"] = "mod";
        auto req2  = buildReq(drogon::Post,
                              std::string{"/api/users/"} + std::to_string(vincentId)
                              + "/role",
                              adminCookie, &body);
        auto resp2 = sendSync(client, req2);
        ASSERT_TRUE(resp2);
        EXPECT_EQ(resp2->statusCode(), drogon::k200OK);

        // Verify role changed via GET /api/users.
        auto req3 = buildReq(drogon::Get, "/api/users", adminCookie);
        auto resp3 = sendSync(client, req3);
        ASSERT_EQ(resp3->statusCode(), drogon::k200OK);
        // Same dangling-temporary caveat as above — bind to a local first.
        const auto j3 = parseJson(resp3);
        for (const auto& u : j3["users"]) {
            if (u["id"].asInt64() == vincentId) {
                EXPECT_EQ(u["role"].asString(), "mod");
            }
        }
    }

    // -------- POST /api/users/{id}/role : self-demote rejected --------
    {
        Json::Value body;
        body["role"] = "viewer";
        // admin id = 1
        auto req  = buildReq(drogon::Post, "/api/users/1/role",
                             adminCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    }

    // -------- DELETE /api/users/{id} : self-delete rejected --------
    {
        auto req  = buildReq(drogon::Delete, "/api/users/1", adminCookie);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    }

    // -------- DELETE /api/users/{id} : admin removes bob --------
    {
        const int before = countAuditRows("user.delete");
        auto req  = buildReq(drogon::Delete,
                             std::string{"/api/users/"} + std::to_string(newUserId),
                             adminCookie);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_EQ(countAuditRows("user.delete"), before + 1);
    }

    // -------- POST /api/logout --------
    {
        const int before = countAuditRows("logout");
        const int sessBefore = countSessions();
        auto req  = buildReq(drogon::Post, "/api/logout", adminCookie);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_EQ(countAuditRows("logout"), before + 1);
        EXPECT_EQ(countSessions(), sessBefore - 1);

        // Re-using the same cookie now fails auth.
        auto req2  = buildReq(drogon::Get, "/api/me", adminCookie);
        auto resp2 = sendSync(client, req2);
        ASSERT_TRUE(resp2);
        EXPECT_EQ(resp2->statusCode(), drogon::k401Unauthorized);
    }

    // -------- /api/login REJECTS query-param token (no fallback at all) --------
    {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/me");
        req->setParameter("token", viewerCookie);    // attempt query-param auth
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        // Must be 401 — the auth path never consults the query string.
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
    }

    // =====================================================================
    // TOTP enrolment + login flow
    //
    // We use 'vincent' (mod after the role-promote subcase above). Login
    // first to get a fresh cookie since the password change earlier
    // revoked older sessions for other accounts but vincent's hasn't
    // been touched.
    // =====================================================================
    std::string vincentCookie;
    {
        Json::Value body;
        body["username"] = "vincent";
        body["password"] = "viewer-pw-1234567";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        vincentCookie = extractSessionCookie(resp);
        ASSERT_FALSE(vincentCookie.empty());
    }

    // -------- /api/me/totp/enroll : unauth -> 401 --------
    {
        auto req  = buildReq(drogon::Post, "/api/me/totp/enroll");
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
    }

    // -------- /api/me/totp/enroll : returns secret + provisioningUri --------
    std::string enrolledSecret;
    {
        auto req  = buildReq(drogon::Post, "/api/me/totp/enroll",
                             vincentCookie);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        ASSERT_TRUE(j.isMember("secret"));
        ASSERT_TRUE(j.isMember("provisioningUri"));
        enrolledSecret = j["secret"].asString();
        EXPECT_EQ(enrolledSecret.size(), 32u);
        EXPECT_EQ(j["provisioningUri"].asString().find("otpauth://totp/"), 0u);
        EXPECT_NE(j["provisioningUri"].asString().find("vincent"),
                  std::string::npos);
    }

    // -------- /api/me/totp/confirm : wrong code -> 400 --------
    {
        Json::Value body;
        body["code"] = "000000";
        auto req  = buildReq(drogon::Post, "/api/me/totp/confirm",
                             vincentCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    }

    // -------- /api/me/totp/confirm : correct code -> 200 --------
    {
        Json::Value body;
        body["code"] = makeCurrentTotp(enrolledSecret);
        auto req  = buildReq(drogon::Post, "/api/me/totp/confirm",
                             vincentCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_TRUE(resp);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_TRUE(j["totpEnabled"].asBool());
    }

    // -------- /api/me reflects totpEnabled=true --------
    {
        auto req  = buildReq(drogon::Get, "/api/me", vincentCookie);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_TRUE(j["totpEnabled"].asBool());
    }

    // -------- /api/me/totp/enroll while already enrolled -> 409 --------
    {
        auto req  = buildReq(drogon::Post, "/api/me/totp/enroll",
                             vincentCookie);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k409Conflict);
        auto j = parseJson(resp);
        EXPECT_EQ(j["error"].asString(), "already_enrolled");
    }

    // -------- Login without TOTP code now fails (totp_required) --------
    {
        Json::Value body;
        body["username"] = "vincent";
        body["password"] = "viewer-pw-1234567";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k401Unauthorized);
        auto j = parseJson(resp);
        EXPECT_EQ(j["error"].asString(), "totp_required");
    }

    // -------- Login with wrong TOTP -> 401 totp_required --------
    {
        Json::Value body;
        body["username"] = "vincent";
        body["password"] = "viewer-pw-1234567";
        body["totp"]     = "000000";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k401Unauthorized);
        auto j = parseJson(resp);
        EXPECT_EQ(j["error"].asString(), "totp_required");
    }

    // -------- Login with correct TOTP -> 200 + cookie --------
    std::string vincentMfaCookie;
    {
        Json::Value body;
        body["username"] = "vincent";
        body["password"] = "viewer-pw-1234567";
        body["totp"]     = makeCurrentTotp(enrolledSecret);
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        vincentMfaCookie = extractSessionCookie(resp);
        EXPECT_EQ(vincentMfaCookie.size(), 64u);
    }

    // -------- /api/me/totp/disable : missing code -> 400 --------
    {
        auto req  = buildReq(drogon::Post, "/api/me/totp/disable",
                             vincentMfaCookie);
        auto resp = sendSync(client, req);
        EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    }

    // -------- /api/me/totp/disable : wrong code -> 401 --------
    {
        Json::Value body;
        body["code"] = "000000";
        auto req  = buildReq(drogon::Post, "/api/me/totp/disable",
                             vincentMfaCookie, &body);
        auto resp = sendSync(client, req);
        EXPECT_EQ(resp->statusCode(), drogon::k401Unauthorized);
    }

    // -------- /api/me/totp/disable : correct code -> 200 --------
    {
        Json::Value body;
        body["code"] = makeCurrentTotp(enrolledSecret);
        auto req  = buildReq(drogon::Post, "/api/me/totp/disable",
                             vincentMfaCookie, &body);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        auto j = parseJson(resp);
        EXPECT_FALSE(j["totpEnabled"].asBool());
    }

    // -------- Subsequent login no longer requires TOTP --------
    {
        Json::Value body;
        body["username"] = "vincent";
        body["password"] = "viewer-pw-1234567";
        auto req  = buildReq(drogon::Post, "/api/login", {}, &body);
        auto resp = sendSync(client, req);
        ASSERT_EQ(resp->statusCode(), drogon::k200OK);
        EXPECT_FALSE(extractSessionCookie(resp).empty());
    }
}
