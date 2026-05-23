// SPDX-License-Identifier: Apache-2.0
//
// Integration test for LogsController.
//
// Spin up a real Drogon instance on a free localhost port, register the
// WebSocketController + auth filter, drive a drogon::WebSocketClient
// against it, and verify:
//   * Connecting WITHOUT a session cookie fails (filter rejects the upgrade
//     with HTTP 401; the WS client surfaces this via the response).
//   * Connecting WITH a valid cookie succeeds and immediately receives the
//     backfill events that were already on the bus.
//   * Subsequent publishes are forwarded as text frames.
//
// Single-instance constraint: same as auth/endpoints_test.cpp — Drogon's
// app() is a process-wide singleton, so all assertions fold into one
// TEST() body. Each sub-scope is independently debuggable.

#include "auth/endpoints.hpp"
#include "auth/middleware.hpp"
#include "auth/password.hpp"
#include "auth/session.hpp"

#include "db/connection.hpp"
#include "db/migrations.hpp"
#include "db/repositories/instances_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include "log/events.hpp"

#include "ws/bus_registry.hpp"
#include "ws/logs_controller.hpp"

#include <drogon/Cookie.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/WebSocketClient.h>
#include <drogon/WebSocketConnection.h>

#include <gtest/gtest.h>
#include <json/json.h>
#include <json/reader.h>
#include <json/value.h>
#include <json/writer.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// ---------- shared helpers --------------------------------------------------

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
             / ("acc_ws_e2e_" + std::to_string(rng()) + "_"
                + std::to_string(::getpid()));
    fs::create_directories(dir);
    return dir / "test.db";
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

// ---------- Drogon harness --------------------------------------------------

struct Harness {
    uint16_t                              port{0};
    std::thread                           runner;
    std::shared_ptr<acc::db::Connection>  sharedConn;
    std::mutex                            connMu;
    std::atomic<bool>                     started{false};
    fs::path                              dbPath;
    acc::ws::BusRegistry                  busRegistry;
    std::string                           instanceId{"inst-WS-1"};
};

Harness& harness()
{
    static Harness h;
    return h;
}

std::shared_ptr<acc::db::Connection> testConnFactory()
{
    auto& h = harness();
    std::lock_guard lock{h.connMu};
    return h.sharedConn;
}

void ensureDrogonStarted()
{
    auto& h = harness();
    if (h.started.load()) return;

    h.dbPath     = makeTempDb();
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

    // Seed the instance row the WS controller will look up.
    {
        acc::db::InstanceRow row{};
        row.id        = h.instanceId;
        row.name      = "ws-test-instance";
        row.udpPort   = 19231;
        row.tcpPort   = 19232;
        row.status    = "running";
        row.createdAt = 1;
        row.updatedAt = 1;
        row.configDir = "/tmp/acc-ws-test-cfg";
        acc::db::insertInstance(*h.sharedConn, row);
    }

    h.port = pickFreePort();
    ASSERT_GT(h.port, 0u) << "could not pick a free port for Drogon harness";

    // Wire auth endpoints (so /api/login is available to mint a cookie).
    acc::auth::EndpointDeps deps;
    deps.connectionFactory     = &testConnFactory;
    deps.secureCookie          = false;
    deps.sessionTtl            = std::chrono::hours{1};
    deps.rateLimit.maxFailures = 1'000'000;

    // Wire the WS controller's deps.
    acc::ws::LogsControllerDeps wsDeps;
    wsDeps.busRegistry       = &h.busRegistry;
    wsDeps.connectionFactory = &testConnFactory;
    wsDeps.backfillSize      = 100;
    acc::ws::setLogsControllerDeps(wsDeps);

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

drogon::HttpClientPtr httpClient()
{
    auto& h = harness();
    return drogon::HttpClient::newHttpClient(
        std::string{"http://127.0.0.1:"} + std::to_string(h.port));
}

drogon::HttpRequestPtr buildLoginReq()
{
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->setPath("/api/login");
    Json::Value body;
    body["username"] = "admin";
    body["password"] = "admin-pw-1234567";
    Json::StreamWriterBuilder bld;
    bld["indentation"] = "";
    req->setBody(Json::writeString(bld, body));
    req->addHeader("Content-Type", "application/json");
    return req;
}

std::string loginAndGetCookie()
{
    auto client = httpClient();
    auto [res, resp] = client->sendRequest(buildLoginReq(), 5.0);
    EXPECT_EQ(res, drogon::ReqResult::Ok);
    EXPECT_EQ(resp->statusCode(), drogon::k200OK);
    const auto& c = resp->getCookie(std::string{acc::auth::kSessionCookieName});
    return c.value();
}

// Collected message + close state for one WS client. The client itself is
// owned by the state so the connection survives the dialWs() return —
// otherwise the WebSocketClientPtr would drop to zero and the underlying
// connection would close before the caller exercises live forwarding.
struct WsClientState {
    std::mutex                  mu;
    std::condition_variable     cv;
    std::vector<std::string>    messages;
    bool                        closed{false};
    drogon::ReqResult           result{drogon::ReqResult::Ok};
    int                         handshakeStatus{0};
    drogon::WebSocketClientPtr  client;     // keep-alive so the conn stays open
};

// Try to open a WS connection and collect responses for `dur` ms. Returns
// the populated state. `cookieVal` is empty to deliberately test the
// unauthenticated path.
std::shared_ptr<WsClientState> dialWs(
    const std::string& path,
    const std::string& cookieVal,
    std::chrono::milliseconds wait = 500ms)
{
    auto& h = harness();
    auto  state = std::make_shared<WsClientState>();

    state->client = drogon::WebSocketClient::newWebSocketClient(
        "127.0.0.1", h.port, /*useSSL=*/false);
    auto& client = state->client;
    client->setMessageHandler(
        [state](std::string&& message,
                const drogon::WebSocketClientPtr&,
                const drogon::WebSocketMessageType&) {
            std::lock_guard lock{state->mu};
            state->messages.push_back(std::move(message));
            state->cv.notify_all();
        });
    client->setConnectionClosedHandler(
        [state](const drogon::WebSocketClientPtr&) {
            std::lock_guard lock{state->mu};
            state->closed = true;
            state->cv.notify_all();
        });

    auto req = drogon::HttpRequest::newHttpRequest();
    req->setPath(path);
    if (!cookieVal.empty()) {
        req->addCookie(std::string{acc::auth::kSessionCookieName}, cookieVal);
    }

    client->connectToServer(req,
        [state](drogon::ReqResult r,
                const drogon::HttpResponsePtr& resp,
                const drogon::WebSocketClientPtr&) {
            std::lock_guard lock{state->mu};
            state->result = r;
            if (resp) {
                state->handshakeStatus = static_cast<int>(resp->statusCode());
            }
            state->cv.notify_all();
        });

    // Wait for some activity (messages, closure, or handshake response).
    std::unique_lock lock{state->mu};
    state->cv.wait_for(lock, wait, [&]() {
        return state->closed || !state->messages.empty()
               || state->handshakeStatus >= 400;
    });
    // Keep client alive a bit longer for trailing messages.
    lock.unlock();
    std::this_thread::sleep_for(50ms);
    return state;
}

// Pump events into the bus from outside. `tsMs` is the event's source
// timestamp (epoch millis); 0 => unknown (WS falls back to wall-clock).
void publish(const acc::log::LogEvent& ev, std::int64_t tsMs = 0)
{
    auto& h = harness();
    auto bus = h.busRegistry.getOrCreate(h.instanceId);
    bus->publish(ev, tsMs);
}

}  // namespace

// =========================================================================
// Single combined test — Drogon framework runs once per process.
// =========================================================================

TEST(LogsControllerE2E, FullFlow)
{
    ensureDrogonStarted();

    const std::string path = "/ws/instance/" + harness().instanceId + "/logs";

    // -------- unauth: no cookie -> filter 401s the upgrade --------
    {
        auto state = dialWs(path, /*cookieVal=*/{}, /*wait=*/1000ms);
        // The handshake fails: either the result is not Ok or we see
        // a 401 status. Drogon's WS client surfaces 401s as a
        // BadResponse + 401 in `resp`.
        std::lock_guard lock{state->mu};
        EXPECT_TRUE(state->messages.empty())
            << "got messages despite no auth: " << state->messages.size();
        EXPECT_TRUE(state->result != drogon::ReqResult::Ok
                    || state->handshakeStatus == 401
                    || state->closed)
            << "expected upgrade to fail; result="
            << static_cast<int>(state->result)
            << " status=" << state->handshakeStatus
            << " closed=" << state->closed;
    }

    const std::string cookie = loginAndGetCookie();
    ASSERT_FALSE(cookie.empty());

    // Seed two backfill events BEFORE the client connects. Give the first a
    // known source timestamp so we can assert it survives bus -> backfill ->
    // envelope (the fix: events carry their real log time, not connect time).
    constexpr std::int64_t kSeedTs = 1700000000000LL;
    publish(acc::log::ServerStartingEvent{42}, kSeedTs);
    publish(acc::log::NrClientsOnlineEvent{3});

    // -------- auth + backfill --------
    {
        auto state = dialWs(path, cookie, /*wait=*/1500ms);
        // Give backfill time to arrive.
        {
            std::unique_lock lock{state->mu};
            state->cv.wait_for(lock, 1000ms, [&]() {
                return state->messages.size() >= 2;
            });
        }
        std::lock_guard lock{state->mu};
        ASSERT_GE(state->messages.size(), 2u);
        // Parse the first two messages — they should be the backfill in
        // chronological order: server_starting then nr_clients_online.
        auto parse = [](const std::string& s) {
            Json::CharReaderBuilder b;
            Json::Value             v;
            std::string             errs;
            const std::unique_ptr<Json::CharReader> r{b.newCharReader()};
            r->parse(s.data(), s.data() + s.size(), &v, &errs);
            return v;
        };
        auto j0 = parse(state->messages[0]);
        auto j1 = parse(state->messages[1]);
        EXPECT_EQ(j0["type"].asString(), "server_starting");
        EXPECT_EQ(j0["data"]["version"].asInt(), 42);
        EXPECT_EQ(j1["type"].asString(), "nr_clients_online");
        EXPECT_EQ(j1["data"]["clients"].asInt(), 3);
        EXPECT_TRUE(j0.isMember("ts"));
        // The carried source timestamp must survive to the wire (not be
        // overwritten with connect/publish wall-clock).
        EXPECT_EQ(j0["ts"].asInt64(), kSeedTs);
    }

    // -------- live forward: publish after connect, expect a message --------
    {
        // Reset: connect a fresh client, then publish a NEW event and
        // assert the client received THAT specific event (after backfill).
        auto state = dialWs(path, cookie, /*wait=*/500ms);
        const auto baseline = ([&]() {
            std::lock_guard lock{state->mu};
            return state->messages.size();
        })();

        publish(acc::log::TrackEvent{"silverstone"});

        {
            std::unique_lock lock{state->mu};
            state->cv.wait_for(lock, 1500ms, [&]() {
                return state->messages.size() > baseline;
            });
        }
        std::lock_guard lock{state->mu};
        ASSERT_GT(state->messages.size(), baseline);
        // Find the live message.
        bool found = false;
        for (std::size_t i = baseline; i < state->messages.size(); ++i) {
            Json::CharReaderBuilder b;
            Json::Value             v;
            std::string             errs;
            const std::unique_ptr<Json::CharReader> r{b.newCharReader()};
            r->parse(state->messages[i].data(),
                     state->messages[i].data() + state->messages[i].size(),
                     &v, &errs);
            if (v["type"].asString() == "track"
                && v["data"]["track"].asString() == "silverstone") {
                found = true;
                break;
            }
        }
        EXPECT_TRUE(found) << "live TrackEvent not forwarded to client";
    }

    // -------- nonexistent instance id -> upgrade accepted then closed --------
    {
        auto state = dialWs("/ws/instance/does-not-exist/logs", cookie,
                            /*wait=*/1000ms);
        std::lock_guard lock{state->mu};
        // The controller validates the instance id against the DB and
        // calls shutdown() on miss. We assert that no `type:track` /
        // `type:server_starting` style payloads reached the client —
        // i.e. nothing from any other instance's bus leaked here.
        for (const auto& m : state->messages) {
            Json::CharReaderBuilder b;
            Json::Value             v;
            std::string             errs;
            const std::unique_ptr<Json::CharReader> r{b.newCharReader()};
            r->parse(m.data(), m.data() + m.size(), &v, &errs);
            if (v.isObject() && v.isMember("type")) {
                ADD_FAILURE() << "unexpected event leaked to unknown-instance "
                                 "connection: " << m;
            }
        }
        // Connection should also be closed by the server.
        EXPECT_TRUE(state->closed)
            << "connection to unknown instance should be closed by server";
    }

    // -------- L4: charset constraint — disallowed character in id -----------
    //
    // The extractInstanceId regex was tightened from `[^/]+` to
    // `[A-Za-z0-9._-]{1,64}` (L4 security hardening). Paths containing
    // characters outside that set must be rejected with no event delivery.
    // We test several representative disallowed characters.
    {
        const std::vector<std::string> badPaths = {
            "/ws/instance/has space/logs",      // space
            "/ws/instance/has@at/logs",         // '@'
            "/ws/instance/has%2F/logs",         // percent-encoded slash
            "/ws/instance/has!/logs",           // '!'
            "/ws/instance/" + std::string(65, 'a') + "/logs",  // 65 chars > 64
        };
        for (const auto& badPath : badPaths) {
            auto state = dialWs(badPath, cookie, /*wait=*/500ms);
            std::lock_guard lock{state->mu};
            EXPECT_TRUE(state->messages.empty())
                << "disallowed-charset path '" << badPath
                << "' should produce no events; got " << state->messages.size();
            // The WS controller rejects the ID and closes the connection, OR
            // the Drogon route regex never matches and the upgrade is refused.
            // Either way the client should end up with no events.
        }
    }

    // -------- L4: charset constraint — valid id with all allowed chars ------
    //
    // IDs that consist entirely of [A-Za-z0-9._-] must still pass through
    // the regex and reach the DB-lookup step (which returns "not found",
    // closing the connection — but NOT before the regex matched).
    // We seed an instance with a name that uses the boundary chars and verify
    // the connection is established long enough to receive the "not found"
    // close, proving the regex matched.
    {
        const std::string validEdgeId = "Abc-123.ok_id";

        // Seed the DB row for this edge-case id.
        {
            auto conn = testConnFactory();
            acc::db::InstanceRow row{};
            row.id        = validEdgeId;
            row.name      = "charset-edge-test";
            row.udpPort   = 19233;
            row.tcpPort   = 19234;
            row.status    = "running";
            row.createdAt = 1;
            row.updatedAt = 1;
            row.configDir = "/tmp/acc-ws-charset-test";
            acc::db::insertInstance(*conn, row);
        }

        // The controller should accept the upgrade (regex matches, DB found)
        // and the connection stays open long enough to get backfill (empty).
        const std::string validPath =
            "/ws/instance/" + validEdgeId + "/logs";
        auto state = dialWs(validPath, cookie, /*wait=*/800ms);
        std::lock_guard lock{state->mu};
        // The connection should NOT be immediately closed by the server —
        // a valid id with an existing DB row means the upgrade succeeds.
        EXPECT_FALSE(state->closed)
            << "valid-charset instance id '" << validEdgeId
            << "' should not be rejected by the WS regex";
    }
}
