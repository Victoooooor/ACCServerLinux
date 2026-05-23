// SPDX-License-Identifier: Apache-2.0
//
// Tests for instance/config{,_io}.hpp.
//
// Coverage:
//   * Round-trip: struct -> JSON -> struct preserves equality.
//   * Parse a hand-written JSON blob matching accweb's expected shape
//     and assert every field lands in the right C++ slot.
//   * Atomic write to a tmpdir, read back, asserts equality of the full
//     InstanceConfig.
//   * Optional-field absence: builds JSON without an omitempty field,
//     parses, asserts std::nullopt.
//   * Malformed JSON throws JsonSchemaError.
//   * Missing required file (settings.json) throws.

#include "instance/config.hpp"
#include "instance/config_io.hpp"
#include "instance/config_json.hpp"

#include <gtest/gtest.h>

#include <json/json.h>
#include <json/value.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>

namespace fs = std::filesystem;
using namespace acc::instance;

namespace {

// Per-test temp directory, auto-cleaned on test teardown. We use a
// monotonic counter + random suffix to avoid collisions in parallel
// runs.
class TempDir {
public:
    TempDir()
    {
        std::random_device rd;
        std::mt19937       rng(rd());
        path_ = fs::temp_directory_path()
              / ("acc_cfg_test_" + std::to_string(rng()) + "_"
                 + std::to_string(::getpid()));
        fs::create_directories(path_);
    }

    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path_, ec);  // best-effort
    }

    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;

    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

// Builds an InstanceConfig with every field set to a distinctive,
// non-default value so equality checks catch any field that fails to
// round-trip. Optionals are populated to exercise the present branch.
InstanceConfig makeFullyPopulatedConfig()
{
    InstanceConfig cfg;

    cfg.configuration = ConfigurationConfig{
        .configVersion   = 1,
        .udpPort         = 9011,
        .tcpPort         = 9012,
        .maxConnections  = 60,
        .registerToLobby = 0,
        .lanDiscovery    = 1,
        .publicIP        = "203.0.113.42",
    };

    cfg.settings = SettingsConfig{
        .configVersion              = 1,
        .serverName                 = "Test Server",
        .password                   = "join-pw",
        .adminPassword              = "admin-pw",
        .spectatorPassword          = "spec-pw",
        .trackMedalsRequirement     = 2,
        .safetyRatingRequirement    = 70,
        .racecraftRatingRequirement = 50,
        .ignorePrematureDisconnects = 0,
        .dumpLeaderboards           = 1,
        .isRaceLocked               = 0,
        .randomizeTrackWhenEmpty    = 1,
        .maxCarSlots                = 24,
        .centralEntryListPath       = "../shared/entries",
        .shortFormationLap          = 1,
        .allowAutoDQ                = 0,
        .dumpEntryList              = 1,
        .formationLapType           = 0,
        .carGroup                   = "GT3",
    };

    cfg.event = EventConfig{
        .configVersion             = 1,
        .track                     = "spa",
        .preRaceWaitingTimeSeconds = 60,
        .sessionOverTimeSeconds    = 180,
        .ambientTemp               = 24,
        .trackTemp                 = 32,
        .cloudLevel                = 0.7,
        .rain                      = 0.4,
        .weatherRandomness         = 4,
        .sessions =
            {
                SessionSettings{.hourOfDay = 9, .dayOfWeekend = 1,
                                .timeMultiplier = 1, .sessionType = "P",
                                .sessionDurationMinutes = 15},
                SessionSettings{.hourOfDay = 14, .dayOfWeekend = 2,
                                .timeMultiplier = 6, .sessionType = "Q",
                                .sessionDurationMinutes = 20},
                SessionSettings{.hourOfDay = 16, .dayOfWeekend = 3,
                                .timeMultiplier = 12, .sessionType = "R",
                                .sessionDurationMinutes = 90},
            },
        .metaData                      = "season=2026",
        .postQualySeconds              = 30,
        .postRaceSeconds               = 45,
        .simracerWeatherConditions     = 1,
        .isFixedConditionQualification = 1,
    };

    cfg.eventRules = EventRulesConfig{
        .configVersion                        = 1,
        .qualifyStandingType                  = 2,
        .pitWindowLengthSec                   = 600,
        .driverStintTimeSec                   = 3600,
        .mandatoryPitstopCount                = 1,
        .maxTotalDrivingTime                  = 7200,
        .maxDriversCount                      = 4,
        .isRefuellingAllowedInRace            = true,
        .isRefuellingTimeFixed                = true,
        .isMandatoryPitstopRefuellingRequired = true,
        .isMandatoryPitstopTyreChangeRequired = true,
        .isMandatoryPitstopSwapDriverRequired = true,
        .tyreSetCount                         = 12,
    };

    cfg.entrylist = EntrylistConfig{
        .configVersion = 1,
        .entries =
            {
                EntrySettings{
                    .drivers =
                        {
                            DriverSettings{
                                .firstName      = "Ada",
                                .lastName       = "Lovelace",
                                .shortName      = "ALO",
                                .driverCategory = 3,
                                .playerID       = "S76561198000000001",
                                .nationality    = 9,
                            },
                            // Second driver: optional fields explicitly
                                // omitted (std::nullopt by default) to
                                // exercise the absent-side of the round
                                // trip. We build it field-by-field instead
                                // of with designated init because GCC's
                                // -Wmissing-field-initializers complains
                                // about partially-specified aggregates.
                                []{
                                    DriverSettings d;
                                    d.playerID = "S76561198000000002";
                                    return d;
                                }(),
                        },
                    .raceNumber                   = 64,
                    .forcedCarModel               = 12,
                    .overrideDriverInfo           = 1,
                    .isServerAdmin                = 1,
                    .customCar                    = "skin01.json",
                    .overrideCarModelForCustomCar = 0,
                    .ballastKg                    = 30,
                    .restrictor                   = 10,
                    .defaultGridPosition          = 1,
                },
            },
        .forceEntryList = 1,
    };

    cfg.assistRules = AssistRulesConfig{
        .configVersion            = 1,
        .stabilityControlLevelMax = 50,
        .disableAutosteer         = 1,
        .disableAutoLights        = 1,
        .disableAutoWiper         = 1,
        .disableAutoEngineStart   = 1,
        .disableAutoPitLimiter    = 1,
        .disableAutoGear          = 0,
        .disableAutoClutch        = 1,
        .disableIdealLine         = 1,
    };

    cfg.bop = BopConfig{
        .configVersion = 1,
        .entries =
            {
                BopEntry{.track = "spa",   .carModel = 12, .ballastKg = 20, .restrictor = 5},
                BopEntry{.track = "monza", .carModel = 15, .ballastKg = -10, .restrictor = 0},
            },
    };

    return cfg;
}

}  // namespace

// ---------- Per-struct round trip ----------

TEST(ConfigJson, ConfigurationRoundTrip)
{
    const auto cfg = makeFullyPopulatedConfig().configuration;
    EXPECT_EQ(configurationFromJson(toJson(cfg)), cfg);
}

TEST(ConfigJson, SettingsRoundTrip)
{
    const auto cfg = makeFullyPopulatedConfig().settings;
    EXPECT_EQ(settingsFromJson(toJson(cfg)), cfg);
}

TEST(ConfigJson, EventRoundTrip)
{
    const auto cfg = makeFullyPopulatedConfig().event;
    EXPECT_EQ(eventFromJson(toJson(cfg)), cfg);
}

TEST(ConfigJson, EventRulesRoundTrip)
{
    const auto cfg = makeFullyPopulatedConfig().eventRules;
    EXPECT_EQ(eventRulesFromJson(toJson(cfg)), cfg);
}

TEST(ConfigJson, EntrylistRoundTrip)
{
    const auto cfg = makeFullyPopulatedConfig().entrylist;
    EXPECT_EQ(entrylistFromJson(toJson(cfg)), cfg);
}

TEST(ConfigJson, AssistRulesRoundTrip)
{
    const auto cfg = makeFullyPopulatedConfig().assistRules;
    EXPECT_EQ(assistRulesFromJson(toJson(cfg)), cfg);
}

TEST(ConfigJson, BopRoundTrip)
{
    const auto cfg = makeFullyPopulatedConfig().bop;
    EXPECT_EQ(bopFromJson(toJson(cfg)), cfg);
}

// ---------- Parse a hand-written blob shaped exactly like accweb's ----------

TEST(ConfigJson, ParsesAccWebShapedSettings)
{
    // This is the literal text accServer.exe expects, copied from a real
    // running instance's settings.json. The Go decoder reads exactly the
    // same shape, so this confirms our parser matches the wire format.
    const std::string text = R"({
        "configVersion": 1,
        "serverName": "AccWeb Server",
        "password": "joinpw",
        "adminPassword": "adminpw",
        "spectatorPassword": "specpw",
        "trackMedalsRequirement": 0,
        "safetyRatingRequirement": -1,
        "racecraftRatingRequirement": -1,
        "ignorePrematureDisconnects": 1,
        "dumpLeaderboards": 0,
        "isRaceLocked": 1,
        "randomizeTrackWhenEmpty": 0,
        "maxCarSlots": 30,
        "centralEntryListPath": "",
        "shortFormationLap": 0,
        "allowAutoDQ": 1,
        "dumpEntryList": 0,
        "formationLapType": 3,
        "carGroup": "FreeForAll"
    })";

    Json::CharReaderBuilder b;
    Json::Value             v;
    std::string             err;
    std::istringstream      iss(text);
    ASSERT_TRUE(Json::parseFromStream(b, iss, &v, &err)) << err;

    const auto s = settingsFromJson(v);
    EXPECT_EQ(s.serverName, "AccWeb Server");
    EXPECT_EQ(s.password, "joinpw");
    EXPECT_EQ(s.adminPassword, "adminpw");
    EXPECT_EQ(s.spectatorPassword, "specpw");
    EXPECT_EQ(s.safetyRatingRequirement, -1);
    EXPECT_EQ(s.racecraftRatingRequirement, -1);
    EXPECT_EQ(s.maxCarSlots, 30);
    EXPECT_EQ(s.formationLapType, 3);
    EXPECT_EQ(s.carGroup, "FreeForAll");
}

TEST(ConfigJson, ParsesAccWebShapedEntrylist)
{
    const std::string text = R"({
        "configVersion": 1,
        "entries": [
            {
                "drivers": [
                    {
                        "firstName": "John",
                        "lastName": "Doe",
                        "shortName": "DOE",
                        "playerID": "S76561198000000001",
                        "driverCategory": 3
                    }
                ],
                "raceNumber": 1,
                "forcedCarModel": -1,
                "overrideDriverInfo": 0,
                "customCar": "",
                "overrideCarModelForCustomCar": 0
            }
        ],
        "forceEntryList": 0
    })";

    Json::CharReaderBuilder b;
    Json::Value             v;
    std::string             err;
    std::istringstream      iss(text);
    ASSERT_TRUE(Json::parseFromStream(b, iss, &v, &err)) << err;

    const auto e = entrylistFromJson(v);
    ASSERT_EQ(e.entries.size(), 1u);
    const auto& entry = e.entries[0];
    ASSERT_EQ(entry.drivers.size(), 1u);
    const auto& d = entry.drivers[0];
    EXPECT_EQ(*d.firstName, "John");
    EXPECT_EQ(*d.lastName, "Doe");
    EXPECT_EQ(d.playerID, "S76561198000000001");
    EXPECT_EQ(*d.driverCategory, 3);
    // ballastKg / restrictor were absent (omitempty) — must be nullopt.
    EXPECT_FALSE(entry.ballastKg.has_value());
    EXPECT_FALSE(entry.restrictor.has_value());
    EXPECT_FALSE(entry.defaultGridPosition.has_value());
}

// ---------- Optional-field handling ----------

TEST(ConfigJson, OptionalFieldsAbsentInJsonBecomeNullopt)
{
    // A driver with only the required playerID. All optional pointer
    // fields in Go's struct should land as std::nullopt.
    Json::Value driver(Json::objectValue);
    driver["playerID"] = "S76561198000000099";

    const auto d = driverFromJson(driver);
    EXPECT_EQ(d.playerID, "S76561198000000099");
    EXPECT_FALSE(d.firstName.has_value());
    EXPECT_FALSE(d.lastName.has_value());
    EXPECT_FALSE(d.shortName.has_value());
    EXPECT_FALSE(d.driverCategory.has_value());
    EXPECT_FALSE(d.nationality.has_value());
}

TEST(ConfigJson, OptionalFieldsAbsentInStructAreOmittedInJson)
{
    DriverSettings d;
    d.playerID = "S76561198000000077";
    // All other fields left as std::nullopt.

    const auto j = toJson(d);
    EXPECT_TRUE(j.isObject());
    EXPECT_EQ(j["playerID"].asString(), "S76561198000000077");
    // Per Go's `omitempty`, absent fields are omitted entirely.
    EXPECT_FALSE(j.isMember("firstName"));
    EXPECT_FALSE(j.isMember("nationality"));
}

TEST(ConfigJson, OptionalEventTrackTempIsOmitWhenAbsent)
{
    EventConfig e;
    e.track = "spa";
    // trackTemp left as std::nullopt.
    const auto j = toJson(e);
    EXPECT_FALSE(j.isMember("trackTemp"));
    // Round-trip preserves nullopt.
    const auto back = eventFromJson(j);
    EXPECT_FALSE(back.trackTemp.has_value());
}

// ---------- Error paths ----------

TEST(ConfigJson, MalformedJsonThrows)
{
    // Driver missing required playerID.
    Json::Value obj(Json::objectValue);
    obj["firstName"] = "Alice";
    EXPECT_THROW(driverFromJson(obj), JsonSchemaError);
}

TEST(ConfigJson, WrongTypeForFieldThrows)
{
    Json::Value obj(Json::objectValue);
    obj["udpPort"]        = "not-a-number";
    obj["tcpPort"]        = 9232;
    obj["maxConnections"] = 30;
    EXPECT_THROW(configurationFromJson(obj), JsonSchemaError);
}

TEST(ConfigJson, ParseFromInvalidJsonStringThrows)
{
    // Reading a file with garbage contents must throw JsonSchemaError
    // via readInstanceConfig.
    TempDir td;
    {
        std::ofstream out(td.path() / "settings.json");
        out << "{this is not valid json";
    }
    EXPECT_THROW(readInstanceConfig(td.path()), JsonSchemaError);
}

// ---------- Disk I/O ----------

TEST(ConfigIO, WriteThenReadRoundTrip)
{
    TempDir td;
    const auto original = makeFullyPopulatedConfig();

    ASSERT_NO_THROW(writeInstanceConfig(td.path(), original));

    // Files must exist with the expected accweb names.
    for (const auto* name :
         {"configuration.json", "settings.json", "event.json",
          "eventRules.json", "entrylist.json", "assistRules.json",
          "bop.json"}) {
        EXPECT_TRUE(fs::exists(td.path() / name))
            << "missing: " << name;
        // No .tmp files left behind.
        EXPECT_FALSE(fs::exists(td.path() / (std::string(name) + ".tmp")))
            << "stale tmp: " << name;
    }

    InstanceConfig roundtripped;
    ASSERT_NO_THROW(roundtripped = readInstanceConfig(td.path()));
    EXPECT_EQ(roundtripped, original);
}

TEST(ConfigIO, MissingSettingsJsonThrows)
{
    TempDir td;
    // Create a valid configuration.json but no settings.json — must throw.
    {
        std::ofstream out(td.path() / "configuration.json");
        out << R"({"configVersion":1,"udpPort":9001,"tcpPort":9002,
                  "maxConnections":30,"registerToLobby":1,"lanDiscovery":0,
                  "publicIP":""})";
    }
    EXPECT_THROW(readInstanceConfig(td.path()), std::system_error);
}

TEST(ConfigIO, MissingOptionalFilesUseDefaults)
{
    TempDir td;
    // Only settings.json present (the one mandatory file).
    {
        const auto j = toJson(makeFullyPopulatedConfig().settings);
        Json::StreamWriterBuilder b;
        std::ofstream             out(td.path() / "settings.json");
        out << Json::writeString(b, j);
    }

    InstanceConfig cfg;
    ASSERT_NO_THROW(cfg = readInstanceConfig(td.path()));
    // Missing files default-construct, preserving the configVersion
    // sentinel.
    EXPECT_EQ(cfg.configuration.configVersion, 1);
    EXPECT_EQ(cfg.event.configVersion, 1);
    EXPECT_EQ(cfg.eventRules.configVersion, 1);
    EXPECT_EQ(cfg.entrylist.configVersion, 1);
    EXPECT_EQ(cfg.assistRules.configVersion, 1);
    EXPECT_EQ(cfg.bop.configVersion, 1);
    // The one populated file lands correctly.
    EXPECT_EQ(cfg.settings.serverName, "Test Server");
}

TEST(ConfigIO, AtomicWriteDoesNotLeaveTmpOnSuccess)
{
    TempDir td;
    writeInstanceConfig(td.path(), makeFullyPopulatedConfig());

    for (const auto& entry : fs::directory_iterator(td.path())) {
        EXPECT_FALSE(entry.path().extension() == ".tmp")
            << "stale tmp file: " << entry.path();
    }
}

TEST(ConfigIO, WritingToNewSubdirectoryCreatesIt)
{
    TempDir td;
    const auto nested = td.path() / "instance-42" / "cfg";
    ASSERT_FALSE(fs::exists(nested));

    writeInstanceConfig(nested, makeFullyPopulatedConfig());

    EXPECT_TRUE(fs::is_directory(nested));
    EXPECT_TRUE(fs::exists(nested / "settings.json"));
}
