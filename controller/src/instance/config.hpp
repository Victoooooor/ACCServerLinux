// SPDX-License-Identifier: Apache-2.0 AND MIT
// SPDX-FileCopyrightText: 2026 Victor Zhang
// SPDX-FileCopyrightText: 2019 assetto-corsa-web (accweb contributors)
//
// ACC dedicated server JSON config models.
//
// Ported from accweb's `internal/pkg/instance/config.go` (commit c4e4f37).
// accweb is MIT; full permission notice in /NOTICE.
// Each struct here mirrors one of the seven JSON files that accServer.exe
// reads from its `cfg/` directory:
//
//   configuration.json -> ConfigurationConfig
//   settings.json      -> SettingsConfig
//   event.json         -> EventConfig
//   eventRules.json    -> EventRulesConfig
//   entrylist.json     -> EntrylistConfig (+ EntrySettings, EntryDriver)
//   assistRules.json   -> AssistRulesConfig
//   bop.json           -> BopConfig (+ BopEntry)
//
// `InstanceConfig` aggregates all seven so callers can pass a single value
// through the system.
//
// Field naming rule: C++ identifiers are camelCase to MATCH the JSON keys
// 1:1 (which themselves match Go's `json:"..."` tags). Round-tripping is
// the contract this struct exists to satisfy — accServer.exe is strict
// about key spelling.
//
// Optional Go fields (`*int`, `*string`, or `omitempty`) become
// std::optional<T>; missing keys parse as std::nullopt and serializing a
// std::nullopt omits the key entirely.
//
// Integer widths: explicit int32_t / uint32_t. ACC's int fields fit in 32
// bits and many are enum-like (0/1 flags, port numbers, session minutes,
// nationality codes); 32-bit signed matches Go's `int` on Windows for the
// ranges actually used. configVersion lives at top of every file.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace acc::instance {

// ---------- configuration.json ----------

struct ConfigurationConfig {
    int32_t     configVersion{1};
    int32_t     udpPort{9231};
    int32_t     tcpPort{9232};
    int32_t     maxConnections{85};
    int32_t     registerToLobby{1};
    int32_t     lanDiscovery{0};
    std::string publicIP;

    friend bool operator==(const ConfigurationConfig&,
                           const ConfigurationConfig&) = default;
};

// ---------- settings.json ----------

struct SettingsConfig {
    int32_t     configVersion{1};
    std::string serverName;
    std::string password;
    std::string adminPassword;
    std::string spectatorPassword;
    int32_t     trackMedalsRequirement{0};
    int32_t     safetyRatingRequirement{-1};
    int32_t     racecraftRatingRequirement{-1};
    // Default 0 because accServer.exe under Wine emits a fatal-tagged ERR
    // and refuses to keep serving when this is non-zero (Kunos's anti-Wine
    // safeguard). The accweb Go default is 1; we deliberately diverge for
    // the Linux/Wine deployment target.
    int32_t     ignorePrematureDisconnects{0};
    int32_t     dumpLeaderboards{0};
    int32_t     isRaceLocked{1};
    int32_t     randomizeTrackWhenEmpty{0};
    int32_t     maxCarSlots{30};
    std::string centralEntryListPath;
    int32_t     shortFormationLap{0};
    int32_t     allowAutoDQ{1};
    int32_t     dumpEntryList{0};
    int32_t     formationLapType{3};
    std::string carGroup;

    friend bool operator==(const SettingsConfig&,
                           const SettingsConfig&) = default;
};

// ---------- event.json ----------

struct SessionSettings {
    int32_t     hourOfDay{12};
    int32_t     dayOfWeekend{1};
    int32_t     timeMultiplier{1};
    std::string sessionType;            // "P" | "Q" | "R"
    int32_t     sessionDurationMinutes{20};

    friend bool operator==(const SessionSettings&,
                           const SessionSettings&) = default;
};

struct EventConfig {
    int32_t                      configVersion{1};
    std::string                  track;
    int32_t                      preRaceWaitingTimeSeconds{30};
    int32_t                      sessionOverTimeSeconds{120};
    int32_t                      ambientTemp{22};
    std::optional<int32_t>       trackTemp;          // omitempty in Go
    double                       cloudLevel{0.3};
    double                       rain{0.0};
    int32_t                      weatherRandomness{1};
    std::vector<SessionSettings> sessions;
    std::string                  metaData;
    int32_t                      postQualySeconds{10};
    int32_t                      postRaceSeconds{15};
    int32_t                      simracerWeatherConditions{0};
    int32_t                      isFixedConditionQualification{0};

    friend bool operator==(const EventConfig&, const EventConfig&) = default;
};

// ---------- eventRules.json ----------

struct EventRulesConfig {
    int32_t configVersion{1};
    int32_t qualifyStandingType{1};
    int32_t pitWindowLengthSec{-1};
    int32_t driverStintTimeSec{-1};
    int32_t mandatoryPitstopCount{0};
    int32_t maxTotalDrivingTime{-1};
    int32_t maxDriversCount{1};
    bool    isRefuellingAllowedInRace{true};
    bool    isRefuellingTimeFixed{false};
    bool    isMandatoryPitstopRefuellingRequired{false};
    bool    isMandatoryPitstopTyreChangeRequired{false};
    bool    isMandatoryPitstopSwapDriverRequired{false};
    int32_t tyreSetCount{50};

    friend bool operator==(const EventRulesConfig&,
                           const EventRulesConfig&) = default;
};

// ---------- entrylist.json ----------

// One driver inside an `EntrySettings`. accServer requires `playerID`; the
// other fields are optional metadata used for display / driver categories.
//
// `EntryDriver` is the public alias the task spec uses; we keep
// `DriverSettings` as the literal Go name so the source-mapping is obvious.
struct DriverSettings {
    std::optional<std::string> firstName;
    std::optional<std::string> lastName;
    std::optional<std::string> shortName;
    std::optional<int32_t>     driverCategory;
    std::string                playerID;            // required
    std::optional<int32_t>     nationality;

    friend bool operator==(const DriverSettings&,
                           const DriverSettings&) = default;
};
using EntryDriver = DriverSettings;

struct EntrySettings {
    std::vector<DriverSettings> drivers;
    std::optional<int32_t>      raceNumber;
    std::optional<int32_t>      forcedCarModel;
    int32_t                     overrideDriverInfo{0};
    std::optional<int32_t>      isServerAdmin;
    std::optional<std::string>  customCar;
    int32_t                     overrideCarModelForCustomCar{0};
    std::optional<int32_t>      ballastKg;
    std::optional<int32_t>      restrictor;
    std::optional<int32_t>      defaultGridPosition;

    friend bool operator==(const EntrySettings&,
                           const EntrySettings&) = default;
};

struct EntrylistConfig {
    int32_t                    configVersion{1};
    std::vector<EntrySettings> entries;
    int32_t                    forceEntryList{0};

    friend bool operator==(const EntrylistConfig&,
                           const EntrylistConfig&) = default;
};

// ---------- assistRules.json ----------

struct AssistRulesConfig {
    int32_t configVersion{1};
    int32_t stabilityControlLevelMax{100};
    int32_t disableAutosteer{0};
    int32_t disableAutoLights{0};
    int32_t disableAutoWiper{0};
    int32_t disableAutoEngineStart{0};
    int32_t disableAutoPitLimiter{0};
    int32_t disableAutoGear{0};
    int32_t disableAutoClutch{0};
    int32_t disableIdealLine{0};

    friend bool operator==(const AssistRulesConfig&,
                           const AssistRulesConfig&) = default;
};

// ---------- bop.json ----------

struct BopEntry {
    std::string track;
    int32_t     carModel{0};
    int32_t     ballastKg{0};
    int32_t     restrictor{0};

    friend bool operator==(const BopEntry&, const BopEntry&) = default;
};
// Keep the Go name as an alias so readers can grep the source struct.
using BopSettings = BopEntry;

struct BopConfig {
    int32_t               configVersion{1};
    std::vector<BopEntry> entries;

    friend bool operator==(const BopConfig&, const BopConfig&) = default;
};

// ---------- Aggregate ----------

// Matches Go's `AccConfigFiles` (one struct per JSON file). Note: this
// type itself is *not* serialized as a single JSON blob — each member is
// written to its own file. See config_io.hpp.
struct InstanceConfig {
    ConfigurationConfig configuration;
    SettingsConfig      settings;
    EventConfig         event;
    EventRulesConfig    eventRules;
    EntrylistConfig     entrylist;
    AssistRulesConfig   assistRules;
    BopConfig           bop;

    friend bool operator==(const InstanceConfig&,
                           const InstanceConfig&) = default;
};

}  // namespace acc::instance

// JSON conversion functions live in a separate TU so this header stays
// jsoncpp-free for callers who only need the struct shapes (e.g. test
// builders, hand-written validators).
#include "instance/config_json.hpp"
