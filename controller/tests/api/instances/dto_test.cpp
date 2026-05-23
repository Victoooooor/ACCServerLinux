// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the api/instances DTO layer.
//
// What we cover here:
//   * CreateInstanceRequest round-trips (toJson o fromJson == identity for
//     the fields that participate in the request body).
//   * InstanceSummary / InstanceDetail round-trip.
//   * fromJson rejects malformed input with a precise message in `what()`.
//
// What we deliberately don't cover here (lives in service_test / handlers_test):
//   * Whether the service or handler honours each field — that's a
//     coupling test, not a serialisation one.

#include "api/instances/dto.hpp"

#include <gtest/gtest.h>

#include <json/value.h>
#include <stdexcept>

using namespace acc::api::instances;

namespace {

CreateInstanceRequest makeRequestFixture()
{
    CreateInstanceRequest req;
    req.name = "race-night-1";
    req.config.configuration.udpPort      = 9237;
    req.config.configuration.tcpPort      = 9238;
    req.config.configuration.publicIP     = "203.0.113.42";
    req.config.settings.serverName        = "Wednesday Endurance";
    req.config.settings.password          = "secret";
    req.config.settings.adminPassword     = "admin-pw";
    req.config.event.track                = "imola";
    req.config.event.ambientTemp          = 28;
    req.idleTimeoutSeconds                = 600;
    return req;
}

}  // namespace

// =========================================================================
// CreateInstanceRequest
// =========================================================================

TEST(InstanceDtoTest, CreateRequestRoundTripsTopLevelFields)
{
    auto req = makeRequestFixture();
    auto json = req.toJson();
    auto parsed = CreateInstanceRequest::fromJson(json);

    EXPECT_EQ(parsed.name, req.name);
    EXPECT_EQ(parsed.idleTimeoutSeconds, req.idleTimeoutSeconds);
}

TEST(InstanceDtoTest, CreateRequestRoundTripsNestedConfig)
{
    auto req = makeRequestFixture();
    auto parsed = CreateInstanceRequest::fromJson(req.toJson());

    EXPECT_EQ(parsed.config.configuration.publicIP, req.config.configuration.publicIP);
    EXPECT_EQ(parsed.config.configuration.udpPort, req.config.configuration.udpPort);
    EXPECT_EQ(parsed.config.settings.serverName, req.config.settings.serverName);
    EXPECT_EQ(parsed.config.event.track, req.config.event.track);
    EXPECT_EQ(parsed.config.event.ambientTemp, req.config.event.ambientTemp);
}

TEST(InstanceDtoTest, CreateRequestRejectsMissingName)
{
    Json::Value j(Json::objectValue);
    j["config"] = Json::Value(Json::objectValue);
    EXPECT_THROW({
        (void)CreateInstanceRequest::fromJson(j);
    }, std::invalid_argument);
}

TEST(InstanceDtoTest, CreateRequestRejectsEmptyName)
{
    Json::Value j;
    j["name"]   = "";
    j["config"] = Json::Value(Json::objectValue);
    EXPECT_THROW({
        (void)CreateInstanceRequest::fromJson(j);
    }, std::invalid_argument);
}

TEST(InstanceDtoTest, CreateRequestRejectsMissingConfig)
{
    Json::Value j;
    j["name"] = "abc";
    EXPECT_THROW({
        (void)CreateInstanceRequest::fromJson(j);
    }, std::invalid_argument);
}

TEST(InstanceDtoTest, CreateRequestAcceptsAbsentIdleTimeout)
{
    Json::Value j;
    j["name"]   = "ok";
    j["config"] = Json::Value(Json::objectValue);
    auto parsed = CreateInstanceRequest::fromJson(j);
    EXPECT_FALSE(parsed.idleTimeoutSeconds.has_value());
}

TEST(InstanceDtoTest, CreateRequestRejectsAbsurdIdleTimeout)
{
    Json::Value j;
    j["name"]   = "ok";
    j["config"] = Json::Value(Json::objectValue);
    j["idleTimeoutSeconds"] = 10 * 24 * 60 * 60;   // 10 days, > 1 week cap
    EXPECT_THROW({
        (void)CreateInstanceRequest::fromJson(j);
    }, std::invalid_argument);
}

// =========================================================================
// InstanceSummary
// =========================================================================

TEST(InstanceDtoTest, SummaryRoundTrips)
{
    InstanceSummary s;
    s.id            = "11111111-2222-3333-4444-555555555555";
    s.name          = "race-1";
    s.status        = "running";
    s.udpPort       = 9231;
    s.tcpPort       = 9232;
    s.createdAt     = 1234567890;
    s.ownerUsername = "alice";

    auto parsed = InstanceSummary::fromJson(s.toJson());
    EXPECT_EQ(parsed.id, s.id);
    EXPECT_EQ(parsed.name, s.name);
    EXPECT_EQ(parsed.status, s.status);
    EXPECT_EQ(parsed.udpPort, s.udpPort);
    EXPECT_EQ(parsed.tcpPort, s.tcpPort);
    EXPECT_EQ(parsed.createdAt, s.createdAt);
    EXPECT_EQ(parsed.ownerUsername, s.ownerUsername);
}

TEST(InstanceDtoTest, SummaryNullOwnerRoundTripsAsAbsent)
{
    InstanceSummary s;
    s.id        = "abc";
    s.name      = "n";
    s.status    = "stopped";
    s.udpPort   = 1;
    s.tcpPort   = 2;
    s.createdAt = 0;
    s.ownerUsername = std::nullopt;

    auto j = s.toJson();
    ASSERT_TRUE(j.isMember("ownerUsername"));
    EXPECT_TRUE(j["ownerUsername"].isNull());

    auto parsed = InstanceSummary::fromJson(j);
    EXPECT_FALSE(parsed.ownerUsername.has_value());
}

// =========================================================================
// InstanceDetail
// =========================================================================

TEST(InstanceDtoTest, DetailRoundTrips)
{
    InstanceDetail d;
    d.summary.id          = "abc";
    d.summary.name        = "n";
    d.summary.status      = "paused";
    d.summary.udpPort     = 9235;
    d.summary.tcpPort     = 9236;
    d.summary.createdAt   = 42;
    d.config.settings.serverName = "saved-server";
    d.config.event.track         = "monza";
    d.containerId         = "deadbeef";
    d.sidecarContainerId  = "cafebabe";

    auto parsed = InstanceDetail::fromJson(d.toJson());
    EXPECT_EQ(parsed.summary.id, d.summary.id);
    EXPECT_EQ(parsed.summary.status, d.summary.status);
    EXPECT_EQ(parsed.config.settings.serverName, d.config.settings.serverName);
    EXPECT_EQ(parsed.config.event.track, d.config.event.track);
    EXPECT_EQ(parsed.containerId, d.containerId);
    EXPECT_EQ(parsed.sidecarContainerId, d.sidecarContainerId);
}

TEST(InstanceDtoTest, DetailRejectsMissingConfig)
{
    InstanceDetail d;
    d.summary.id        = "x";
    d.summary.name      = "y";
    d.summary.status    = "stopped";
    d.summary.udpPort   = 1;
    d.summary.tcpPort   = 2;
    d.summary.createdAt = 0;

    auto j = d.toJson();
    j.removeMember("config");
    EXPECT_THROW({
        (void)InstanceDetail::fromJson(j);
    }, std::invalid_argument);
}
