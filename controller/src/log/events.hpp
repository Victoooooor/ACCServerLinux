// SPDX-License-Identifier: Apache-2.0 AND MIT
// SPDX-FileCopyrightText: 2026 Victor Zhang
// SPDX-FileCopyrightText: 2019 assetto-corsa-web (accweb contributors)
//
// Event JSON shapes derived from accweb's internal/pkg/event/ types
// (MIT) so JSON consumers downstream of either project see the same
// `.type` discriminator. See /NOTICE for accweb's full permission text.
//
// Parsed events emitted by the ACC dedicated-server log parser.
//
// Design: each event kind is its own struct holding *only* the typed fields
// extracted from a matching log line. The umbrella `LogEvent` is a
// std::variant over every concrete kind.
//
// Why std::variant (vs a tagged enum + union, or an inheritance hierarchy):
//   * Compile-time exhaustiveness — adding a new event without updating
//     `toJson` is a compile error via std::visit.
//   * No heap allocation. Events are cheap value types passed by reference
//     into downstream consumers (Drogon WebSocket fan-out, persistence, etc.).
//   * No virtual dispatch / RTTI cost. The parser produces millions of these
//     over a season; the variant lives on the stack.
//
// JSON shape mirrors accweb's Go originals (see internal/pkg/event/) so the
// existing React/TypeScript frontend can consume our payloads unchanged. Field
// names use Go's lowerCamelCase convention rather than C++ snake_case.

#pragma once

#include <json/value.h>

#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace acc::log {

// ---------------------------------------------------------------------------
// Concrete event payloads
// ---------------------------------------------------------------------------

// "Server starting with version <N>"
struct ServerStartingEvent {
    int version{};
};

// "RegisterToLobby TCP connection failed"
struct LobbyConnectionFailedEvent {};

// "RegisterToLobby succeeded"
struct LobbyConnectionSucceededEvent {};

// "<N> client(s) online"
struct NrClientsOnlineEvent {
    int clients{};
};

// "Track <name> was set and updated"
struct TrackEvent {
    std::string track;
};

// "Session changed: <old> -> <new> <digit>"
struct SessionChangedEvent {
    std::string oldSession;
    std::string newSession;
};

// "Detected sessionPhase <old> -> <new> (<sessionType>)"
struct SessionPhaseChangedEvent {
    std::string oldPhase;
    std::string newPhase;
    std::string sessionType;
};

// "Resetting race weekend"
struct ResettingRaceEvent {};

// "New connection request: id <id> <name> S<steamID> on car model <N>"
struct NewConnectionEvent {
    int         connectionId{};
    std::string driverName;
    std::string steamId;  // includes leading "S"
    int         carModel{};
};

// "Creating new car connection: carId <N>, carModel <N>, raceNumber #<N>"
struct NewCarEvent {
    int carId{};
    int carModel{};
    int raceNumber{};
};

// "Sent handshake response for car <N> connection <N> with ..."
struct HandshakeEvent {
    int carId{};
    int connectionId{};
};

// "Removing dead connection <N>"
struct DeadConnectionEvent {
    int connectionId{};
};

// "Purging car_id <N>"
struct CarPurgeEvent {
    int carId{};
};

// "Lap carId ..., driverId ..., lapTime M:SS:fff, timestampMS ..., flags: ...
//  , S1 ..., S2 ..., S3 ..., fuel ..., HasCut, InLap, OutLap, SessionOver"
//
// Used for both the "finished lap" and "current lap (35791:23:647 sentinel)"
// matchers. The two share an identical payload; the parser distinguishes via
// the `isCurrent` flag (Go used two handlers/two events of the same shape).
struct LapEvent {
    bool        isCurrent{};   // true if produced by the "currLap" matcher
    int         carId{};
    int         driverId{};
    int         lapTimeMs{};
    int         timestampMs{};
    int         flags{};
    std::string s1;
    int         s1Ms{};
    std::string s2;
    int         s2Ms{};
    std::string s3;
    int         s3Ms{};
    int         fuel{};
    bool        hasCut{};
    bool        inLap{};
    bool        outLap{};
    bool        sessionOver{};
};

// "  Car <N> Pos <N>"
struct GridPositionEvent {
    int carId{};
    int position{};
};

// "CHAT <name>: <message>"
struct ChatEvent {
    std::string driverName;
    std::string message;
};

// "Updated leaderboard for <N> clients (<session>-<phase> <N> min)"
struct SessionUpdateEvent {
    std::string sessionType;
    std::string sessionPhase;
    int         remainingMinutes{};
};

// "Updated <N> clients with new damage zones for car <N>"
struct NewDamageEvent {
    int carId{};
};

// "Received Ping spike from connectionId <N>; <N> vs. avg <N> ms, is capped to <N>"
struct PingSpikeEvent {
    int connectionId{};
    int ping{};
    int avg{};
    int capped{};
};

// ---------------------------------------------------------------------------
// Sum type
// ---------------------------------------------------------------------------

using LogEvent = std::variant<
    ServerStartingEvent,
    LobbyConnectionFailedEvent,
    LobbyConnectionSucceededEvent,
    NrClientsOnlineEvent,
    TrackEvent,
    SessionChangedEvent,
    SessionPhaseChangedEvent,
    ResettingRaceEvent,
    NewConnectionEvent,
    NewCarEvent,
    HandshakeEvent,
    DeadConnectionEvent,
    CarPurgeEvent,
    LapEvent,
    GridPositionEvent,
    ChatEvent,
    SessionUpdateEvent,
    NewDamageEvent,
    PingSpikeEvent>;

// Stable string tag for an event variant — matches the eventBase() names used
// by accweb so JSON consumers can switch on `.type`.
[[nodiscard]] std::string_view eventTypeName(const LogEvent& ev) noexcept;

// Serialise to jsoncpp (Drogon's JSON impl). The result has shape:
//   { "type": "<eventTypeName>", "data": { ...payload-specific... } }
//
// Field names inside `data` match accweb's existing JSON (lowerCamelCase) so
// the frontend remains compatible.
[[nodiscard]] Json::Value toJson(const LogEvent& ev);

}  // namespace acc::log
