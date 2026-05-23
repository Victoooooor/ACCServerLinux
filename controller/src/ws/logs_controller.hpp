// SPDX-License-Identifier: Apache-2.0
//
// WebSocket controller for live log streaming.
//
// Route: `/ws/instance/{instanceId}/logs`
//
// Connection lifecycle:
//   1. Upgrade request hits the `RequireAuth` filter (registered as a
//      constraint on the WS route). Filter validates the HttpOnly session
//      cookie and either:
//        - 401s the upgrade (Drogon never invokes our controller), OR
//        - attaches user info to the request attributes and forwards.
//      This is the exact same filter our REST endpoints use — no
//      duplicated cookie parsing in this module. See registerLogsRoutes()
//      below for the constraint wiring.
//
//   2. `handleNewConnection` extracts the instance id from the URL,
//      verifies the instance exists in the DB (via InstancesRepo, supplied
//      by the EndpointDeps), subscribes to the bus, and sends the
//      backfill (last 100 events) as the first batch of frames.
//
//   3. `handleNewMessage` parses each client frame as JSON. Two commands
//      are supported:
//        {"type":"filter","level":"error"}    — per-connection filter
//        {"type":"replay","since":<eventId>}  — re-send buffered events
//
//   4. `handleConnectionClosed` unsubscribes from the bus.
//
// Per-connection state lives in a small `ConnState` struct attached via
// `WebSocketConnection::setContext`.
//
// Wire protocol (server -> client):
//   Text frames containing JSON of shape
//     { "type": "<eventTypeName>",
//       "ts":   <unix-millis>,
//       "data": { ...event-specific... } }
//   produced by `acc::log::toJson()` (the existing serializer) wrapped
//   with a top-level `ts` field this module adds at publish time.

#pragma once

#include "db/connection.hpp"
#include "ws/bus_registry.hpp"

#include <drogon/HttpAppFramework.h>
#include <drogon/WebSocketConnection.h>
#include <drogon/WebSocketController.h>

#include <functional>
#include <memory>
#include <string>

namespace acc::ws {

// Dependency bundle for the WS routes. Mirrors `acc::auth::EndpointDeps` —
// main.cpp constructs the factories at startup and hands them in.
struct LogsControllerDeps {
    // Bus registry — must outlive Drogon's app().run(). Stored as a raw
    // pointer because the controller is created via Drogon's DrObject
    // reflection (no ctor args possible).
    BusRegistry* busRegistry{nullptr};

    // Per-request DB connection factory; used to verify the requested
    // instance id exists before we accept the upgrade.
    std::function<std::shared_ptr<acc::db::Connection>()> connectionFactory;

    // How many recent events to send as initial backfill on connect. 100
    // matches the "Live streaming model" section of architecture.md.
    int backfillSize{100};
};

// Wire deps into the controller singleton. Must be called once at startup
// BEFORE the WS route receives its first connection. Subsequent calls
// replace the deps (test-only behaviour).
void setLogsControllerDeps(LogsControllerDeps deps);

// Drogon WS controller. We expose only the type — Drogon's DrObject
// reflection registers the path via WS_PATH_LIST. Concrete path is set
// in logs_controller.cpp.
class LogsController
    : public drogon::WebSocketController<LogsController, /*autoCreate=*/true>
{
public:
    void handleNewConnection(const drogon::HttpRequestPtr& req,
                             const drogon::WebSocketConnectionPtr& wsConn) override;

    void handleNewMessage(const drogon::WebSocketConnectionPtr& wsConn,
                          std::string&&                          message,
                          const drogon::WebSocketMessageType&    type) override;

    void handleConnectionClosed(
        const drogon::WebSocketConnectionPtr& wsConn) override;

    WS_PATH_LIST_BEGIN
    // Filter name MUST match the DrObject reflection identifier, which
    // includes the namespace path. acc::auth::RequireAuth is the same
    // filter the REST routes use — see auth/endpoints.cpp.
    //
    // Charset `[A-Za-z0-9._-]{1,64}` mirrors the extractInstanceId()
    // constraint in logs_controller.cpp so that Drogon's routing layer and
    // our own extraction regex agree on what constitutes a valid instance id
    // segment (L4 security hardening).
    WS_ADD_PATH_VIA_REGEX(R"(^/ws/instance/[A-Za-z0-9._-]{1,64}/logs/?$)",
                          "acc::auth::RequireAuth");
    WS_PATH_LIST_END
};

}  // namespace acc::ws
