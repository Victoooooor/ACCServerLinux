// SPDX-License-Identifier: Apache-2.0
//
// JSON (de)serialization for the ACC config structs declared in config.hpp.
//
// Why two free functions per struct (toJson / fromJson) instead of an
// intrusive method or ADL trait?
//
//   * Keeps config.hpp jsoncpp-free for callers that only want shapes.
//   * Free functions are trivially testable in isolation.
//   * Avoids the overload-set / SFINAE gymnastics of a generic
//     to_json/from_json trait while still letting *us* implement them with
//     a small set of helper templates inside config.cpp.
//   * Throws std::runtime_error with a field path on schema violations so
//     callers can surface useful errors to the UI.
//
// Round-trip guarantee: for every struct S, S original; equals
// fromJson<S>(toJson(original)) modulo std::optional<>{} round-tripping
// to absent keys.

#pragma once

#include "instance/config.hpp"

#include <json/value.h>

#include <stdexcept>
#include <string>

namespace acc::instance {

// Thrown when fromJson encounters a missing required field, wrong type,
// or enum value violating the schema. `what()` includes a JSON pointer
// style field path (e.g. `event.sessions[1].sessionType`).
class JsonSchemaError : public std::runtime_error {
public:
    explicit JsonSchemaError(const std::string& msg)
        : std::runtime_error(msg) {}
};

Json::Value toJson(const ConfigurationConfig&);
Json::Value toJson(const SettingsConfig&);
Json::Value toJson(const SessionSettings&);
Json::Value toJson(const EventConfig&);
Json::Value toJson(const EventRulesConfig&);
Json::Value toJson(const DriverSettings&);
Json::Value toJson(const EntrySettings&);
Json::Value toJson(const EntrylistConfig&);
Json::Value toJson(const AssistRulesConfig&);
Json::Value toJson(const BopEntry&);
Json::Value toJson(const BopConfig&);

ConfigurationConfig configurationFromJson(const Json::Value&);
SettingsConfig      settingsFromJson(const Json::Value&);
SessionSettings     sessionSettingsFromJson(const Json::Value&);
EventConfig         eventFromJson(const Json::Value&);
EventRulesConfig    eventRulesFromJson(const Json::Value&);
DriverSettings      driverFromJson(const Json::Value&);
EntrySettings       entryFromJson(const Json::Value&);
EntrylistConfig     entrylistFromJson(const Json::Value&);
AssistRulesConfig   assistRulesFromJson(const Json::Value&);
BopEntry            bopEntryFromJson(const Json::Value&);
BopConfig           bopFromJson(const Json::Value&);

}  // namespace acc::instance
