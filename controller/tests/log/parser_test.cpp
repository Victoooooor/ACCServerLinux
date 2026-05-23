// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for acc::log::Parser. Each event variant gets at least one
// representative line. Lines were synthesised from the regex patterns in
// accweb's internal/pkg/server_manager/events/logparser/logparser.go — the
// upstream Go package does not ship test fixtures.

#include "log/events.hpp"
#include "log/parser.hpp"

#include <gtest/gtest.h>

#include <json/value.h>
#include <json/writer.h>

#include <sstream>
#include <string>
#include <type_traits>
#include <variant>

using acc::log::CarPurgeEvent;
using acc::log::ChatEvent;
using acc::log::DeadConnectionEvent;
using acc::log::GridPositionEvent;
using acc::log::HandshakeEvent;
using acc::log::LapEvent;
using acc::log::LobbyConnectionFailedEvent;
using acc::log::LobbyConnectionSucceededEvent;
using acc::log::LogEvent;
using acc::log::NewCarEvent;
using acc::log::NewConnectionEvent;
using acc::log::NewDamageEvent;
using acc::log::NrClientsOnlineEvent;
using acc::log::Parser;
using acc::log::PingSpikeEvent;
using acc::log::ResettingRaceEvent;
using acc::log::ServerStartingEvent;
using acc::log::SessionChangedEvent;
using acc::log::SessionPhaseChangedEvent;
using acc::log::SessionUpdateEvent;
using acc::log::TrackEvent;

// --------------------------------------------------------------------------
// Helper: pull the concrete payload out, or fail the test with a useful
// message naming the (wrong) variant index.
// --------------------------------------------------------------------------
template <class T>
const T& expectVariant(const LogEvent& ev)
{
    const T* p = std::get_if<T>(&ev);
    EXPECT_NE(p, nullptr) << "wrong variant: index=" << ev.index();
    static T fallback{};
    return p ? *p : fallback;
}

class ParserTest : public ::testing::Test {
protected:
    Parser parser;
};

// ---------- simple events ------------------------------------------------

TEST_F(ParserTest, ServerStarting)
{
    auto ev = parser.parseLine("Server starting with version 1635");
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(expectVariant<ServerStartingEvent>(*ev).version, 1635);
}

TEST_F(ParserTest, LobbyFailed)
{
    auto ev = parser.parseLine(
        "RegisterToLobby TCP connection failed: timeout");
    ASSERT_TRUE(ev.has_value());
    (void)expectVariant<LobbyConnectionFailedEvent>(*ev);
}

TEST_F(ParserTest, LobbySucceeded)
{
    auto ev = parser.parseLine("RegisterToLobby succeeded");
    ASSERT_TRUE(ev.has_value());
    (void)expectVariant<LobbyConnectionSucceededEvent>(*ev);
}

TEST_F(ParserTest, NrClientsOnline)
{
    auto ev = parser.parseLine("12 client(s) online");
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(expectVariant<NrClientsOnlineEvent>(*ev).clients, 12);
}

TEST_F(ParserTest, Track)
{
    auto ev = parser.parseLine("Track spa was set and updated");
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(expectVariant<TrackEvent>(*ev).track, "spa");
}

TEST_F(ParserTest, SessionChanged)
{
    auto ev =
        parser.parseLine("Session changed: Practice -> Qualifying 1");
    ASSERT_TRUE(ev.has_value());
    const auto& sc = expectVariant<SessionChangedEvent>(*ev);
    EXPECT_EQ(sc.oldSession, "Practice");
    EXPECT_EQ(sc.newSession, "Qualifying");
}

TEST_F(ParserTest, SessionPhaseChanged)
{
    auto ev = parser.parseLine(
        "Detected sessionPhase <PreSession> -> <Session> (Race)");
    ASSERT_TRUE(ev.has_value());
    const auto& sp = expectVariant<SessionPhaseChangedEvent>(*ev);
    EXPECT_EQ(sp.oldPhase,    "PreSession");
    EXPECT_EQ(sp.newPhase,    "Session");
    EXPECT_EQ(sp.sessionType, "Race");
}

TEST_F(ParserTest, ResettingRace)
{
    auto ev = parser.parseLine("Resetting race weekend");
    ASSERT_TRUE(ev.has_value());
    (void)expectVariant<ResettingRaceEvent>(*ev);
}

TEST_F(ParserTest, NewConnection)
{
    auto ev = parser.parseLine(
        "New connection request: id 42 Bob Racer S76561198000000001 "
        "on car model 12");
    ASSERT_TRUE(ev.has_value());
    const auto& nc = expectVariant<NewConnectionEvent>(*ev);
    EXPECT_EQ(nc.connectionId, 42);
    EXPECT_EQ(nc.driverName,   "Bob Racer");
    EXPECT_EQ(nc.steamId,      "S76561198000000001");
    EXPECT_EQ(nc.carModel,     12);
}

TEST_F(ParserTest, NewCar)
{
    auto ev = parser.parseLine(
        "Creating new car connection: carId 1005, carModel 22, raceNumber #88");
    ASSERT_TRUE(ev.has_value());
    const auto& nc = expectVariant<NewCarEvent>(*ev);
    EXPECT_EQ(nc.carId,      1005);
    EXPECT_EQ(nc.carModel,   22);
    EXPECT_EQ(nc.raceNumber, 88);
}

TEST_F(ParserTest, Handshake)
{
    auto ev = parser.parseLine(
        "Sent handshake response for car 1005 connection 42 with foo");
    ASSERT_TRUE(ev.has_value());
    const auto& h = expectVariant<HandshakeEvent>(*ev);
    EXPECT_EQ(h.carId,        1005);
    EXPECT_EQ(h.connectionId, 42);
}

TEST_F(ParserTest, DeadConnection)
{
    auto ev =
        parser.parseLine("Some prefix. Removing dead connection 7 due to ...");
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(expectVariant<DeadConnectionEvent>(*ev).connectionId, 7);
}

TEST_F(ParserTest, CarPurge)
{
    auto ev = parser.parseLine("Purging car_id 1005");
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(expectVariant<CarPurgeEvent>(*ev).carId, 1005);
}

TEST_F(ParserTest, GridPosition)
{
    auto ev = parser.parseLine("   Car 1005 Pos 3");
    ASSERT_TRUE(ev.has_value());
    const auto& g = expectVariant<GridPositionEvent>(*ev);
    EXPECT_EQ(g.carId,    1005);
    EXPECT_EQ(g.position, 3);
}

TEST_F(ParserTest, Chat)
{
    auto ev = parser.parseLine("CHAT Bob Racer: hello world");
    ASSERT_TRUE(ev.has_value());
    const auto& c = expectVariant<ChatEvent>(*ev);
    EXPECT_EQ(c.driverName, "Bob Racer");
    EXPECT_EQ(c.message,    "hello world");
}

TEST_F(ParserTest, SessionUpdate)
{
    auto ev = parser.parseLine(
        "Updated leaderboard for 24 clients (Race-<Session> 45 min)");
    ASSERT_TRUE(ev.has_value());
    const auto& s = expectVariant<SessionUpdateEvent>(*ev);
    EXPECT_EQ(s.sessionType,      "Race");
    EXPECT_EQ(s.sessionPhase,     "Session");
    EXPECT_EQ(s.remainingMinutes, 45);
}

TEST_F(ParserTest, NewDamage)
{
    auto ev = parser.parseLine(
        "Updated 24 clients with new damage zones for car 1005");
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(expectVariant<NewDamageEvent>(*ev).carId, 1005);
}

TEST_F(ParserTest, PingSpike)
{
    auto ev = parser.parseLine(
        "Received Ping spike from connectionId 7; 450 vs. avg 35 ms, "
        "is capped to 150 (etc)");
    ASSERT_TRUE(ev.has_value());
    const auto& p = expectVariant<PingSpikeEvent>(*ev);
    EXPECT_EQ(p.connectionId, 7);
    EXPECT_EQ(p.ping,         450);
    EXPECT_EQ(p.avg,          35);
    EXPECT_EQ(p.capped,       150);
}

// ---------- Lap events: the most complex regexes -------------------------

TEST_F(ParserTest, LapFull)
{
    // Synthesised from the comment block above handleLap in logparser.go:
    //   Lap carId 1005, driverId 0, lapTime 1:53:895, timestampMS
    //   52610019.000000, flags: 8808693760, S1 0:36:280, S2 0:40:037,
    //   S3 0:37:577, fuel 40.000000, HasCut, InLap, OutLap, SessionOver
    auto ev = parser.parseLine(
        "Lap carId 1005, driverId 0, lapTime 1:53:895, "
        "timestampMS 52610019.000000, flags: 8808693760, "
        "S1 0:36:280, S2 0:40:037, S3 0:37:577, fuel 40.000000"
        ", hasCut, InLap, OutLap, SessionOver");
    ASSERT_TRUE(ev.has_value());
    const auto& l = expectVariant<LapEvent>(*ev);
    EXPECT_FALSE(l.isCurrent);
    EXPECT_EQ(l.carId,       1005);
    EXPECT_EQ(l.driverId,    0);
    EXPECT_EQ(l.lapTimeMs,   1 * 60000 + 53 * 1000 + 895);
    EXPECT_EQ(l.timestampMs, 52610019);
    EXPECT_EQ(l.s1,          "0:36:280");
    EXPECT_EQ(l.s1Ms,        36 * 1000 + 280);
    EXPECT_EQ(l.s2,          "0:40:037");
    EXPECT_EQ(l.s2Ms,        40 * 1000 + 37);
    EXPECT_EQ(l.s3,          "0:37:577");
    EXPECT_EQ(l.s3Ms,        37 * 1000 + 577);
    EXPECT_EQ(l.fuel,        40);
    EXPECT_TRUE(l.hasCut);
    EXPECT_TRUE(l.inLap);
    EXPECT_TRUE(l.outLap);
    EXPECT_TRUE(l.sessionOver);
    EXPECT_EQ(l.flags, 1 + 4 + 8 + 1024);
}

TEST_F(ParserTest, LapMinimalFlags)
{
    // No HasCut / InLap / OutLap / SessionOver — bare lap.
    auto ev = parser.parseLine(
        "Lap carId 42, driverId 1, lapTime 2:05:123, "
        "timestampMS 1000000.000000, flags: 0, "
        "S1 0:30:000, S2 0:45:000, S3 0:50:123, fuel 30.000000");
    ASSERT_TRUE(ev.has_value());
    const auto& l = expectVariant<LapEvent>(*ev);
    EXPECT_FALSE(l.isCurrent);
    EXPECT_EQ(l.carId,    42);
    EXPECT_EQ(l.driverId, 1);
    EXPECT_FALSE(l.hasCut);
    EXPECT_FALSE(l.inLap);
    EXPECT_FALSE(l.outLap);
    EXPECT_FALSE(l.sessionOver);
    EXPECT_EQ(l.flags, 0);
}

TEST_F(ParserTest, LapCurrentSentinel)
{
    // The "current lap" Go regex matches the 35791:23:647 sentinel ACC emits
    // for an in-progress lap whose total time isn't known yet. Note also the
    // double-space variant before "carId" allowed by `Lap  ?carId` — we test
    // the double-space form.
    auto ev = parser.parseLine(
        "Lap  carId 99, driverId 0, lapTime 35791:23:647, "
        "timestampMS 12345.000000, flags: 0, "
        "S1 0:30:000, fuel 50.000000");
    ASSERT_TRUE(ev.has_value());
    const auto& l = expectVariant<LapEvent>(*ev);
    EXPECT_TRUE(l.isCurrent);
    EXPECT_EQ(l.carId,    99);
    EXPECT_EQ(l.driverId, 0);
    EXPECT_EQ(l.s1,       "0:30:000");
    EXPECT_EQ(l.s2,       "");   // optional in currLap regex
    EXPECT_EQ(l.s3,       "");
    EXPECT_EQ(l.fuel,     50);
}

// ---------- Non-matching / edge cases ------------------------------------

TEST_F(ParserTest, EmptyLine)
{
    EXPECT_FALSE(parser.parseLine("").has_value());
}

TEST_F(ParserTest, GarbageLine)
{
    EXPECT_FALSE(parser.parseLine(
                     "[INFO] some unrelated stdout from the server binary")
                     .has_value());
}

TEST_F(ParserTest, TrailingCRLF)
{
    auto ev = parser.parseLine("12 client(s) online\r\n");
    ASSERT_TRUE(ev.has_value());
    EXPECT_EQ(expectVariant<NrClientsOnlineEvent>(*ev).clients, 12);
}

TEST_F(ParserTest, EmbeddedNullRejected)
{
    // A line with an embedded NUL is rejected outright (see parser.cpp).
    std::string s = "12 client(s) online";
    s.insert(s.begin() + 4, '\0');
    EXPECT_FALSE(parser.parseLine(s).has_value());
}

// ---------- Batch / stream APIs ------------------------------------------

TEST_F(ParserTest, ParseStreamSkipsNonMatching)
{
    std::istringstream in{
        "garbage\n"
        "Track monza was set and updated\n"
        "   \n"
        "5 client(s) online\n"};
    auto events = parser.parseStream(in);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(std::get<TrackEvent>(events[0]).track, "monza");
    EXPECT_EQ(std::get<NrClientsOnlineEvent>(events[1]).clients, 5);
}

// ---------- JSON serialisation -------------------------------------------

TEST(EventsJson, ServerStartingRoundTrip)
{
    LogEvent ev = ServerStartingEvent{1635};
    auto root = acc::log::toJson(ev);
    EXPECT_EQ(root["type"].asString(), "server_starting");
    EXPECT_EQ(root["data"]["version"].asInt(), 1635);
}

TEST(EventsJson, LapShape)
{
    LapEvent l{};
    l.isCurrent   = false;
    l.carId       = 1005;
    l.driverId    = 2;
    l.lapTimeMs   = 113895;
    l.timestampMs = 52610019;
    l.s1          = "0:36:280";
    l.s2          = "0:40:037";
    l.s3          = "0:37:577";
    l.fuel        = 40;
    l.hasCut      = true;
    l.flags       = 1;

    auto root = acc::log::toJson(LogEvent{l});
    EXPECT_EQ(root["type"].asString(),         "instance_live_new_lap");
    EXPECT_EQ(root["data"]["carID"].asInt(),    1005);
    EXPECT_EQ(root["data"]["driverIndex"].asInt(), 2);
    EXPECT_EQ(root["data"]["lapTimeMS"].asInt(),   113895);
    EXPECT_EQ(root["data"]["s1"].asString(),       "0:36:280");
    EXPECT_TRUE(root["data"]["hasCut"].asBool());
    EXPECT_EQ(root["data"]["flags"].asInt(),       1);
}

TEST(EventsJson, CurrentLapTypeName)
{
    LapEvent l{};
    l.isCurrent = true;
    auto root = acc::log::toJson(LogEvent{l});
    EXPECT_EQ(root["type"].asString(), "instance_live_curr_lap");
}

TEST(EventsJson, ChatPayload)
{
    LogEvent ev = ChatEvent{"Bob Racer", "hello"};
    auto root = acc::log::toJson(ev);
    EXPECT_EQ(root["type"].asString(),               "instance_live_chat");
    EXPECT_EQ(root["data"]["playerName"].asString(), "Bob Racer");
    EXPECT_EQ(root["data"]["message"].asString(),    "hello");
}
