// SPDX-License-Identifier: MIT

#include "ws/logs_controller.hpp"

#include "db/repositories/instances_repo.hpp"
#include "log/events.hpp"
#include "ws/event_bus.hpp"

#include <drogon/HttpRequest.h>
#include <drogon/HttpTypes.h>
#include <drogon/WebSocketConnection.h>
#include <trantor/utils/Logger.h>

#include <json/json.h>
#include <json/reader.h>
#include <json/value.h>
#include <json/writer.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace acc::ws {

// ---------------------------------------------------------------------------
// File-scope deps (set via setLogsControllerDeps from main.cpp / tests)
// ---------------------------------------------------------------------------
namespace {

std::mutex          g_depsMu;
LogsControllerDeps  g_deps;

LogsControllerDeps currentDeps()
{
    std::lock_guard lock{g_depsMu};
    return g_deps;
}

// Pull the instance id out of `/ws/instance/<id>/logs[/]`. Static regex so
// we compile once.
std::string extractInstanceId(std::string_view path)
{
    static const std::regex re{R"(^/ws/instance/([^/]+)/logs/?$)"};
    std::cmatch m;
    if (!std::regex_match(path.data(), path.data() + path.size(), m, re)) {
        return {};
    }
    return m[1].str();
}

// Compact JSON serialization. Centralised so we don't sprinkle the
// StreamWriterBuilder configuration around.
std::string jsonToString(const Json::Value& v)
{
    Json::StreamWriterBuilder b;
    b["indentation"]  = "";
    b["commentStyle"] = "None";
    return Json::writeString(b, v);
}

std::optional<Json::Value> parseJsonString(std::string_view s)
{
    Json::CharReaderBuilder b;
    Json::Value             v;
    std::string             errs;
    const std::unique_ptr<Json::CharReader> r{b.newCharReader()};
    if (!r->parse(s.data(), s.data() + s.size(), &v, &errs)) {
        return std::nullopt;
    }
    return v;
}

// Wrap a parsed event into the wire JSON: {type, ts, data}. `ts` is the
// publish-time wall-clock — useful for clients that want monotonic UI.
Json::Value envelope(const log::LogEvent& ev, std::int64_t tsMs)
{
    Json::Value inner = log::toJson(ev);   // {type, data}
    inner["ts"] = static_cast<Json::Int64>(tsMs);
    return inner;
}

std::int64_t nowMillis()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(
               system_clock::now().time_since_epoch())
        .count();
}

// Map an event variant to a coarse "level" string. We don't have a real
// severity in the parsed events, but a handful of variants map naturally
// to "error" / "warn" / "info" — enough for a per-connection filter.
std::string_view levelFor(const log::LogEvent& ev)
{
    using namespace log;
    return std::visit(
        [](const auto& concrete) -> std::string_view {
            using T = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<T, LobbyConnectionFailedEvent>) {
                return "error";
            } else if constexpr (std::is_same_v<T, DeadConnectionEvent>) {
                return "warn";
            } else if constexpr (std::is_same_v<T, PingSpikeEvent>) {
                return "warn";
            } else if constexpr (std::is_same_v<T, ChatEvent>) {
                return "info";
            } else {
                return "info";
            }
        },
        ev);
}

// Per-connection state — held in the WebSocketConnection's userData.
//
// We use a shared_ptr because the bus callback captures it weakly so a
// disconnected client's outstanding event delivery becomes a no-op
// instead of UB.
struct ConnState {
    std::string                              instanceId;
    SubscriptionId                           subId{0};
    std::shared_ptr<InstanceEventBus>        bus;

    // Optional per-connection filter. nullopt => no filter, send all.
    std::optional<std::string>               levelFilter;

    // Cancellation flag — set on close so a queued callback doesn't try
    // to send on a closed socket.
    std::atomic<bool>                        closed{false};
};

}  // namespace

void setLogsControllerDeps(LogsControllerDeps deps)
{
    std::lock_guard lock{g_depsMu};
    g_deps = std::move(deps);
}

// ---------------------------------------------------------------------------
// LogsController
// ---------------------------------------------------------------------------

void LogsController::handleNewConnection(
    const drogon::HttpRequestPtr&         req,
    const drogon::WebSocketConnectionPtr& wsConn)
{
    const auto deps = currentDeps();

    if (deps.busRegistry == nullptr || !deps.connectionFactory) {
        LOG_ERROR << "logs_controller: deps not initialised";
        wsConn->shutdown(drogon::CloseCode::kUnexpectedCondition,
                         "server misconfigured");
        return;
    }

    const std::string instanceId = extractInstanceId(req->path());
    if (instanceId.empty()) {
        LOG_WARN << "logs_controller: malformed path " << req->path();
        wsConn->shutdown(drogon::CloseCode::kViolation, "bad path");
        return;
    }

    // Verify the instance exists in the DB. We deliberately use a fresh
    // connection per request (matches the auth filter's pattern) so we
    // never share an sqlite handle across event loops.
    try {
        auto conn = deps.connectionFactory();
        if (!conn) {
            LOG_ERROR << "logs_controller: connection factory returned null";
            wsConn->shutdown(drogon::CloseCode::kUnexpectedCondition,
                             "db unavailable");
            return;
        }
        if (!acc::db::findInstanceById(*conn, instanceId).has_value()) {
            LOG_INFO << "logs_controller: instance not found " << instanceId;
            wsConn->shutdown(drogon::CloseCode::kViolation,
                             "instance not found");
            return;
        }
    } catch (const std::exception& ex) {
        LOG_WARN << "logs_controller: instance lookup failed: " << ex.what();
        wsConn->shutdown(drogon::CloseCode::kUnexpectedCondition,
                         "instance lookup failed");
        return;
    }

    // Allocate per-connection state. shared_ptr because the bus callback
    // captures it weakly.
    auto state = std::make_shared<ConnState>();
    state->instanceId = instanceId;
    state->bus        = deps.busRegistry->getOrCreate(instanceId);
    wsConn->setContext(state);

    // Subscribe BEFORE backfill so we don't miss any event published in
    // the window between recent() and subscribe(). Some events may be
    // delivered twice (once in backfill, once via the subscription) —
    // clients dedupe via `ts`. This is the safer ordering.
    auto weakConn  = std::weak_ptr<drogon::WebSocketConnection>{wsConn};
    auto weakState = std::weak_ptr<ConnState>{state};
    state->subId   = state->bus->subscribe(
        [weakConn, weakState](const log::LogEvent& ev) {
            auto s = weakState.lock();
            if (!s) return;
            if (s->closed.load(std::memory_order_acquire)) return;

            // Per-connection level filter.
            if (s->levelFilter.has_value()
                && levelFor(ev) != *s->levelFilter) {
                return;
            }

            auto conn = weakConn.lock();
            if (!conn || !conn->connected()) return;
            try {
                conn->send(jsonToString(envelope(ev, nowMillis())));
            } catch (const std::exception& ex) {
                LOG_WARN << "logs_controller: send failed: " << ex.what();
            }
        });

    // Backfill: send up to N most recent events.
    const int n = deps.backfillSize > 0 ? deps.backfillSize : 0;
    if (n > 0) {
        const auto recent = state->bus->recent(n);
        for (const auto& ev : recent) {
            try {
                wsConn->send(jsonToString(envelope(ev, nowMillis())));
            } catch (const std::exception& ex) {
                LOG_WARN << "logs_controller: backfill send failed: "
                         << ex.what();
            }
        }
    }
}

void LogsController::handleNewMessage(
    const drogon::WebSocketConnectionPtr& wsConn,
    std::string&&                          message,
    const drogon::WebSocketMessageType&    /*type*/)
{
    auto state = wsConn->getContext<ConnState>();
    if (!state) return;

    auto parsed = parseJsonString(message);
    if (!parsed || !parsed->isObject()) {
        // Malformed messages: silently drop. Returning an error would
        // need a wire protocol for that too, which is out of scope.
        return;
    }

    const std::string cmd = (*parsed)["type"].isString()
                                ? (*parsed)["type"].asString()
                                : std::string{};

    if (cmd == "filter") {
        if ((*parsed)["level"].isString()) {
            state->levelFilter = (*parsed)["level"].asString();
        } else {
            // Clearing: explicit null or missing => no filter.
            state->levelFilter.reset();
        }
        return;
    }

    if (cmd == "replay") {
        // `since` may be an integer event-id OR a unix-millis timestamp.
        // We treat both the same way — return up to capacity() recent
        // events, letting the client filter by id/ts itself. This keeps
        // the server-side bookkeeping minimal.
        if (!state->bus) return;
        const auto cap   = static_cast<int>(state->bus->capacity());
        const auto evs   = state->bus->recent(cap);
        for (const auto& ev : evs) {
            try {
                wsConn->send(jsonToString(envelope(ev, nowMillis())));
            } catch (const std::exception& ex) {
                LOG_WARN << "logs_controller: replay send failed: "
                         << ex.what();
                break;
            }
        }
        return;
    }

    // Unknown commands: silently ignored.
}

void LogsController::handleConnectionClosed(
    const drogon::WebSocketConnectionPtr& wsConn)
{
    auto state = wsConn->getContext<ConnState>();
    if (!state) return;
    state->closed.store(true, std::memory_order_release);
    if (state->bus) {
        state->bus->unsubscribe(state->subId);
    }
    wsConn->clearContext();
}

}  // namespace acc::ws
