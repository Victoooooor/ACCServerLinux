// SPDX-License-Identifier: Apache-2.0 AND MIT
// SPDX-FileCopyrightText: 2026 Victor Zhang
// SPDX-FileCopyrightText: 2019 assetto-corsa-web (accweb contributors)
//
// Regex matchers + ordering ported from accweb's logparser.go (MIT).
// See parser.hpp + /NOTICE for the accweb permission-notice text.
#include "log/parser.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <regex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace acc::log {

namespace {

// --------------------------------------------------------------------------
// Tiny helpers — kept here (not exposed) because they're parser-internal.
// --------------------------------------------------------------------------

// Parse a non-negative integer from a sub-match. Mirrors accweb's `toInt`
// which returns 0 on any error. We accept string_view so we don't allocate a
// fresh std::string per submatch.
[[nodiscard]] int toInt(std::string_view sv) noexcept
{
    int  out = 0;
    auto first = sv.data();
    auto last  = sv.data() + sv.size();
    auto [_, ec] = std::from_chars(first, last, out);
    if (ec != std::errc{}) {
        return 0;
    }
    return out;
}

// Parse "M:SS:fff" into milliseconds. Empty/non-matching input returns 0,
// matching the Go behaviour (timeEr returns nil -> 0).
[[nodiscard]] int timeToMs(std::string_view ts) noexcept
{
    // Static so we pay the compile cost once across all calls.
    static const std::regex timeRe{R"((\d+):(\d+):(\d+))"};
    std::cmatch m;
    if (!std::regex_search(ts.data(), ts.data() + ts.size(), m, timeRe)) {
        return 0;
    }
    // m[1]=minutes m[2]=seconds m[3]=milliseconds-of-second (3 digits in ACC)
    const int mins = toInt({m[1].first, static_cast<size_t>(m[1].length())});
    const int secs = toInt({m[2].first, static_cast<size_t>(m[2].length())});
    const int ms   = toInt({m[3].first, static_cast<size_t>(m[3].length())});
    return mins * 60000 + secs * 1000 + ms;
}

// Trim trailing CR/LF/whitespace (matches Go's strings.TrimSpace which the
// upstream event.go applies before handing us a line — we replicate so callers
// don't have to remember).
[[nodiscard]] std::string_view rstrip(std::string_view sv) noexcept
{
    while (!sv.empty()) {
        const char c = sv.back();
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') {
            sv.remove_suffix(1);
            continue;
        }
        break;
    }
    return sv;
}

// Match-result -> string for a capture group. Avoids one allocation by
// constructing directly from the iterator pair.
[[nodiscard]] inline std::string subStr(const std::cmatch& m, size_t i)
{
    if (i >= m.size() || !m[i].matched) {
        return {};
    }
    return m[i].str();
}

[[nodiscard]] inline std::string_view subView(const std::cmatch& m, size_t i)
{
    if (i >= m.size() || !m[i].matched) {
        return {};
    }
    return std::string_view{m[i].first,
                            static_cast<size_t>(m[i].length())};
}

// Build a LapEvent from a Lap matcher's submatches. `isCurrent` distinguishes
// the two Go regexes (handleLap vs handleCurrLap) that share the same shape.
//
// Index mapping (1-based, matching Go comments above handleLap):
//   1=carId 2=driverId 3=lapMin 4=lapSec 5=lapMs 6=timestampMs 7=flags
//   8=(", S1 x:y:z") 9=S1
//  10=(", S2 x:y:z") 11=S2
//  12=(", S3 x:y:z") 13=S3
//  14=fuel
//  15=(", hasCut")  16=(" ?, InLap")  17=(" ?, OutLap")  18=(" ?, SessionOver")
[[nodiscard]] LapEvent makeLap(const std::cmatch& m, bool isCurrent)
{
    LapEvent ev{};
    ev.isCurrent   = isCurrent;
    ev.carId       = toInt(subView(m, 1));
    ev.driverId    = toInt(subView(m, 2));
    ev.lapTimeMs   = toInt(subView(m, 3)) * 60000
                   + toInt(subView(m, 4)) * 1000
                   + toInt(subView(m, 5));
    ev.timestampMs = toInt(subView(m, 6));
    ev.s1          = subStr(m, 9);
    ev.s1Ms        = timeToMs(ev.s1);
    ev.s2          = subStr(m, 11);
    ev.s2Ms        = timeToMs(ev.s2);
    ev.s3          = subStr(m, 13);
    ev.s3Ms        = timeToMs(ev.s3);
    ev.fuel        = toInt(subView(m, 14));
    ev.hasCut      = !subView(m, 15).empty();
    ev.inLap       = !subView(m, 16).empty();
    ev.outLap      = !subView(m, 17).empty();
    ev.sessionOver = !subView(m, 18).empty();

    // Mirror the Go flag-bit logic byte-for-byte.
    if (ev.hasCut)      { ev.flags += 1; }
    if (ev.outLap)      { ev.flags += 4; }
    if (ev.inLap)       { ev.flags += 8; }
    if (ev.sessionOver) { ev.flags += 1024; }

    return ev;
}

}  // namespace

// ---------------------------------------------------------------------------
// Impl: holds all precompiled regexes. PImpl keeps <regex> out of the public
// header (and out of every TU that #includes parser.hpp).
// ---------------------------------------------------------------------------

struct Parser::Impl {
    // Ordering mirrors makeLogMatchers() in accweb's logparser.go. We try
    // matchers in this order; the first that matches wins.
    //
    // NOTE on the Lap regexes: in Go these are RE2 patterns. ECMAScript
    // (std::regex) supports `(.*?)` non-greedy and `(...)?` optional groups
    // identically. The fragility of the *first* lap regex's S1/S2/S3 being
    // **non-optional** (no trailing `?` after the parenthesised group) is
    // preserved deliberately — accweb relies on it.
    const std::regex serverStarting{R"(^Server starting with version (\d+)$)"};
    const std::regex lobbyFailed   {R"(RegisterToLobby TCP connection failed)"};
    const std::regex lobbySucceeded{R"(RegisterToLobby succeeded)"};
    const std::regex nrClients     {R"(^(\d+) client\(s\) online$)"};
    const std::regex track         {R"(^Track (\w+) was set and updated$)"};
    const std::regex sessionChanged{R"(^Session changed: ([A-Za-z ]+) -> ([A-Za-z ]+) \d$)"};
    const std::regex sessionPhase  {R"(^Detected sessionPhase <([A-Za-z ]+)> -> <([A-Za-z ]+)> \(([A-Za-z ]+)\)$)"};
    const std::regex resettingRace {R"(^Resetting race weekend$)"};
    const std::regex newConnection {R"(^New connection request: id (\d+) (.+) (S\d+) on car model (\d+)$)"};
    const std::regex newCar        {R"(^Creating new car connection: carId (\d+), carModel (\d+), raceNumber #(\d+)$)"};
    const std::regex handshake     {R"(^Sent handshake response for car (\d+) connection (\d+) with)"};
    const std::regex deadConn      {R"(Removing dead connection (\d+))"};
    const std::regex carPurge      {R"(^Purging car_id (\d+)$)"};
    const std::regex lap{
        R"(Lap carId (\d+), driverId (\d+), lapTime (\d+):(\d+):(\d+), )"
        R"(timestampMS (\d+)\.\d+, flags: (.*?))"
        R"((, S1 (\d+:\d+:\d+)))"
        R"((, S2 (\d+:\d+:\d+)))"
        R"((, S3 (\d+:\d+:\d+)), )"
        R"(fuel (\d+)\.\d+)"
        R"((, hasCut)?( ?, InLap)?( ?, OutLap)?( ?, SessionOver)?)"};
    const std::regex currLap{
        R"(Lap  ?carId (\d+), driverId (\d+), lapTime (35791):(23):(647), )"
        R"(timestampMS (\d+)\.\d+, flags: (.*?))"
        R"((, S1 (\d+:\d+:\d+))?)"
        R"((, S2 (\d+:\d+:\d+))?)"
        R"((, S3 (\d+:\d+:\d+))?, )"
        R"(fuel (\d+)\.\d+)"
        R"((, hasCut)?( ?, InLap)?( ?, OutLap)?( ?, SessionOver)?)"};
    const std::regex gridPosition  {R"(^\s*Car (\d+) Pos (\d+)$)"};
    const std::regex chat          {R"(^CHAT (.*?): (.*)$)"};
    const std::regex sessionUpdate {R"(^Updated leaderboard for \d+ clients \(([A-Za-z ]+)-<([-A-Za-z ]+)> (\d+) min\)$)"};
    const std::regex newDamage     {R"(Updated \d+ clients with new damage zones for car (\d+)$)"};
    const std::regex pingSpike     {R"(^Received Ping spike from connectionId (\d+); (\d+) vs. avg (\d+) ms, is capped to (\d+))"};
};

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

Parser::Parser() : impl_{std::make_unique<Impl>()} {}
Parser::~Parser() = default;
Parser::Parser(Parser&&) noexcept            = default;
Parser& Parser::operator=(Parser&&) noexcept = default;

std::optional<LogEvent> Parser::parseLine(std::string_view raw) const
{
    // Defensive: strip embedded NULs and trailing CR/LF that pty bridges
    // sometimes leave behind. The Go version runs strings.TrimSpace upstream.
    const std::string_view sv0 = rstrip(raw);
    // Embedded NUL → bail out early; no ACC log line contains one and
    // feeding the regex engine the NUL is undefined for some patterns.
    if (sv0.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    if (sv0.empty()) {
        return std::nullopt;
    }

    // std::regex_search wants a contiguous range; cmatch iterators are
    // const char*.
    const char* first = sv0.data();
    const char* last  = sv0.data() + sv0.size();
    std::cmatch m;

    // Matchers tried in the same order as accweb's makeLogMatchers().
    // Each branch is one regex_match + a typed event construction.
    // We use regex_match where the original pattern is anchored (`^...$`),
    // else regex_search — keeping the original semantics.

    if (std::regex_search(first, last, m, impl_->serverStarting)) {
        return ServerStartingEvent{toInt(subView(m, 1))};
    }
    if (std::regex_search(first, last, m, impl_->lobbyFailed)) {
        return LobbyConnectionFailedEvent{};
    }
    if (std::regex_search(first, last, m, impl_->lobbySucceeded)) {
        return LobbyConnectionSucceededEvent{};
    }
    if (std::regex_search(first, last, m, impl_->nrClients)) {
        return NrClientsOnlineEvent{toInt(subView(m, 1))};
    }
    if (std::regex_search(first, last, m, impl_->track)) {
        return TrackEvent{subStr(m, 1)};
    }
    if (std::regex_search(first, last, m, impl_->sessionChanged)) {
        return SessionChangedEvent{subStr(m, 1), subStr(m, 2)};
    }
    if (std::regex_search(first, last, m, impl_->sessionPhase)) {
        return SessionPhaseChangedEvent{subStr(m, 1), subStr(m, 2),
                                        subStr(m, 3)};
    }
    if (std::regex_search(first, last, m, impl_->resettingRace)) {
        return ResettingRaceEvent{};
    }
    if (std::regex_search(first, last, m, impl_->newConnection)) {
        return NewConnectionEvent{toInt(subView(m, 1)),
                                  subStr(m, 2),
                                  subStr(m, 3),
                                  toInt(subView(m, 4))};
    }
    if (std::regex_search(first, last, m, impl_->newCar)) {
        return NewCarEvent{toInt(subView(m, 1)),
                           toInt(subView(m, 2)),
                           toInt(subView(m, 3))};
    }
    if (std::regex_search(first, last, m, impl_->handshake)) {
        return HandshakeEvent{toInt(subView(m, 1)), toInt(subView(m, 2))};
    }
    if (std::regex_search(first, last, m, impl_->deadConn)) {
        return DeadConnectionEvent{toInt(subView(m, 1))};
    }
    if (std::regex_search(first, last, m, impl_->carPurge)) {
        return CarPurgeEvent{toInt(subView(m, 1))};
    }

    // Lap matchers: try the full lap first (its S1/S2/S3 groups are mandatory
    // so it's more specific), then the currLap sentinel.
    if (std::regex_search(first, last, m, impl_->lap)) {
        return makeLap(m, /*isCurrent=*/false);
    }
    if (std::regex_search(first, last, m, impl_->currLap)) {
        return makeLap(m, /*isCurrent=*/true);
    }

    if (std::regex_search(first, last, m, impl_->gridPosition)) {
        return GridPositionEvent{toInt(subView(m, 1)), toInt(subView(m, 2))};
    }
    if (std::regex_search(first, last, m, impl_->chat)) {
        return ChatEvent{subStr(m, 1), subStr(m, 2)};
    }
    if (std::regex_search(first, last, m, impl_->sessionUpdate)) {
        return SessionUpdateEvent{subStr(m, 1), subStr(m, 2),
                                  toInt(subView(m, 3))};
    }
    if (std::regex_search(first, last, m, impl_->newDamage)) {
        return NewDamageEvent{toInt(subView(m, 1))};
    }
    if (std::regex_search(first, last, m, impl_->pingSpike)) {
        return PingSpikeEvent{toInt(subView(m, 1)),
                              toInt(subView(m, 2)),
                              toInt(subView(m, 3)),
                              toInt(subView(m, 4))};
    }

    return std::nullopt;
}

std::vector<LogEvent> Parser::parseLines(
    const std::vector<std::string>& lines) const
{
    std::vector<LogEvent> out;
    out.reserve(lines.size());
    for (const auto& line : lines) {
        if (auto ev = parseLine(line)) {
            out.push_back(std::move(*ev));
        }
    }
    return out;
}

std::vector<LogEvent> Parser::parseStream(std::istream& in) const
{
    std::vector<LogEvent> out;
    std::string           line;
    while (std::getline(in, line)) {
        if (auto ev = parseLine(line)) {
            out.push_back(std::move(*ev));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// events.hpp impl — kept in this TU so all variant-handling lives next to the
// parser that produces it.
// ---------------------------------------------------------------------------

std::string_view eventTypeName(const LogEvent& ev) noexcept
{
    return std::visit(
        [](const auto& concrete) -> std::string_view {
            using T = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<T, ServerStartingEvent>) {
                return "server_starting";
            } else if constexpr (std::is_same_v<T, LobbyConnectionFailedEvent>) {
                return "lobby_connection_failed";
            } else if constexpr (std::is_same_v<T, LobbyConnectionSucceededEvent>) {
                return "lobby_connection_succeeded";
            } else if constexpr (std::is_same_v<T, NrClientsOnlineEvent>) {
                return "nr_clients_online";
            } else if constexpr (std::is_same_v<T, TrackEvent>) {
                return "track";
            } else if constexpr (std::is_same_v<T, SessionChangedEvent>) {
                return "instance_live_session_changed";
            } else if constexpr (std::is_same_v<T, SessionPhaseChangedEvent>) {
                return "instance_live_session_phase_changed";
            } else if constexpr (std::is_same_v<T, ResettingRaceEvent>) {
                return "instance_live_reseting_race_weekend";
            } else if constexpr (std::is_same_v<T, NewConnectionEvent>) {
                return "new_connection";
            } else if constexpr (std::is_same_v<T, NewCarEvent>) {
                return "new_car";
            } else if constexpr (std::is_same_v<T, HandshakeEvent>) {
                return "instance_live_new_driver";
            } else if constexpr (std::is_same_v<T, DeadConnectionEvent>) {
                return "instance_live_remove_connection";
            } else if constexpr (std::is_same_v<T, CarPurgeEvent>) {
                return "car_purge";
            } else if constexpr (std::is_same_v<T, LapEvent>) {
                return concrete.isCurrent ? "instance_live_curr_lap"
                                          : "instance_live_new_lap";
            } else if constexpr (std::is_same_v<T, GridPositionEvent>) {
                return "grid_position";
            } else if constexpr (std::is_same_v<T, ChatEvent>) {
                return "instance_live_chat";
            } else if constexpr (std::is_same_v<T, SessionUpdateEvent>) {
                return "session_update";
            } else if constexpr (std::is_same_v<T, NewDamageEvent>) {
                return "instance_live_new_damage_zone";
            } else if constexpr (std::is_same_v<T, PingSpikeEvent>) {
                return "instance_live_ping_spike";
            } else {
                static_assert(!sizeof(T*), "unhandled event variant");
            }
        },
        ev);
}

namespace {

// Per-payload serialisers. Kept as overloads so std::visit dispatches at
// compile time and the compiler can catch a missing overload.

Json::Value payload(const ServerStartingEvent& e)
{
    Json::Value v{Json::objectValue};
    v["version"] = e.version;
    return v;
}
Json::Value payload(const LobbyConnectionFailedEvent&)
{
    return Json::Value{Json::objectValue};
}
Json::Value payload(const LobbyConnectionSucceededEvent&)
{
    return Json::Value{Json::objectValue};
}
Json::Value payload(const NrClientsOnlineEvent& e)
{
    Json::Value v{Json::objectValue};
    v["clients"] = e.clients;
    return v;
}
Json::Value payload(const TrackEvent& e)
{
    Json::Value v{Json::objectValue};
    v["track"] = e.track;
    return v;
}
Json::Value payload(const SessionChangedEvent& e)
{
    Json::Value v{Json::objectValue};
    v["oldSession"] = e.oldSession;
    v["session"]    = e.newSession;
    return v;
}
Json::Value payload(const SessionPhaseChangedEvent& e)
{
    Json::Value v{Json::objectValue};
    v["session"] = e.sessionType;
    v["phase"]   = e.newPhase;
    // accweb sends `remaining` here too (the leaderboard updater fills it),
    // but at parse time we don't know it — emit -1 to match Go's sentinel.
    v["remaining"]  = -1;
    v["oldPhase"]   = e.oldPhase;
    return v;
}
Json::Value payload(const ResettingRaceEvent&)
{
    return Json::Value{Json::objectValue};
}
Json::Value payload(const NewConnectionEvent& e)
{
    Json::Value v{Json::objectValue};
    v["connectionId"] = e.connectionId;
    v["playerName"]   = e.driverName;
    v["steamId"]      = e.steamId;
    v["carModel"]     = e.carModel;
    return v;
}
Json::Value payload(const NewCarEvent& e)
{
    Json::Value v{Json::objectValue};
    v["carID"]      = e.carId;
    v["carModel"]   = e.carModel;
    v["raceNumber"] = e.raceNumber;
    return v;
}
Json::Value payload(const HandshakeEvent& e)
{
    Json::Value v{Json::objectValue};
    v["carID"]        = e.carId;
    v["connectionId"] = e.connectionId;
    return v;
}
Json::Value payload(const DeadConnectionEvent& e)
{
    Json::Value v{Json::objectValue};
    v["connectionId"] = e.connectionId;
    return v;
}
Json::Value payload(const CarPurgeEvent& e)
{
    Json::Value v{Json::objectValue};
    v["carID"] = e.carId;
    return v;
}
Json::Value payload(const LapEvent& e)
{
    Json::Value v{Json::objectValue};
    v["carID"]       = e.carId;
    v["driverIndex"] = e.driverId;
    v["lapTimeMS"]   = e.lapTimeMs;
    v["timestampMS"] = e.timestampMs;
    v["flags"]       = e.flags;
    v["s1"]          = e.s1;
    v["s1MS"]        = e.s1Ms;
    v["s2"]          = e.s2;
    v["s2MS"]        = e.s2Ms;
    v["s3"]          = e.s3;
    v["s3MS"]        = e.s3Ms;
    v["fuel"]        = e.fuel;
    v["hasCut"]      = e.hasCut;
    v["inLap"]       = e.inLap;
    v["outLap"]      = e.outLap;
    v["sessionOver"] = e.sessionOver;
    v["isCurrent"]   = e.isCurrent;
    return v;
}
Json::Value payload(const GridPositionEvent& e)
{
    Json::Value v{Json::objectValue};
    v["carID"]    = e.carId;
    v["position"] = e.position;
    return v;
}
Json::Value payload(const ChatEvent& e)
{
    Json::Value v{Json::objectValue};
    v["playerName"] = e.driverName;
    v["message"]    = e.message;
    return v;
}
Json::Value payload(const SessionUpdateEvent& e)
{
    Json::Value v{Json::objectValue};
    v["sessionType"]      = e.sessionType;
    v["sessionPhase"]     = e.sessionPhase;
    v["remainingMinutes"] = e.remainingMinutes;
    return v;
}
Json::Value payload(const NewDamageEvent& e)
{
    Json::Value v{Json::objectValue};
    v["carID"] = e.carId;
    return v;
}
Json::Value payload(const PingSpikeEvent& e)
{
    Json::Value v{Json::objectValue};
    v["connectionId"] = e.connectionId;
    v["ping"]         = e.ping;
    v["avg"]          = e.avg;
    v["capped"]       = e.capped;
    return v;
}

}  // namespace

Json::Value toJson(const LogEvent& ev)
{
    Json::Value root{Json::objectValue};
    root["type"] = std::string{eventTypeName(ev)};
    root["data"] = std::visit(
        [](const auto& concrete) { return payload(concrete); }, ev);
    return root;
}

}  // namespace acc::log
