// SPDX-License-Identifier: Apache-2.0
//
// JSON <-> struct conversion for ACC config types.
//
// Design: small set of generic helpers (readField / readOptional / setField)
// keep the per-struct functions ~one line per field. Helpers carry the
// JSON-pointer-style field path so error messages pinpoint the offending key.
//
// Validation policy:
//   * Missing required field -> JsonSchemaError.
//   * Wrong JSON type for a present field -> JsonSchemaError.
//   * Unknown extra keys are IGNORED. accweb's Go decoder is forgiving and
//     real-world configs often carry version-specific extras; rejecting
//     them would break forward-compat with future accServer releases.
//   * Optional fields: absent OR explicitly null -> std::nullopt.

#include "instance/config_json.hpp"

#include <json/value.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace acc::instance {

namespace {

// ---------- Field-extraction helpers ----------

[[noreturn]] void fail(const std::string& path, const std::string& reason)
{
    throw JsonSchemaError("schema error at `" + path + "`: " + reason);
}

std::string joinPath(const std::string& parent, const char* field)
{
    return parent.empty() ? std::string{field} : parent + "." + field;
}

// Returns whether the value is present AND non-null. Empty strings and 0
// count as present (matches Go's json decoder semantics for non-pointer
// fields).
bool isPresent(const Json::Value& v)
{
    return !v.isNull();
}

int32_t readInt32(const Json::Value& v, const std::string& path)
{
    if (!v.isIntegral() && !v.isNumeric()) {
        fail(path, "expected integer");
    }
    // jsoncpp returns Int64; bounds-check explicitly.
    const auto i = v.asInt64();
    if (i < std::numeric_limits<int32_t>::min()
        || i > std::numeric_limits<int32_t>::max()) {
        fail(path, "integer out of int32 range");
    }
    return static_cast<int32_t>(i);
}

double readDouble(const Json::Value& v, const std::string& path)
{
    if (!v.isNumeric()) {
        fail(path, "expected number");
    }
    return v.asDouble();
}

bool readBool(const Json::Value& v, const std::string& path)
{
    if (!v.isBool()) {
        fail(path, "expected boolean");
    }
    return v.asBool();
}

std::string readString(const Json::Value& v, const std::string& path)
{
    if (!v.isString()) {
        fail(path, "expected string");
    }
    return v.asString();
}

// ---------- Required field readers ----------

int32_t reqInt32(const Json::Value& obj, const char* key,
                 const std::string& parentPath, int32_t fallback = 0)
{
    const std::string p = joinPath(parentPath, key);
    if (!obj.isMember(key) || !isPresent(obj[key])) {
        // Match Go's zero-value behaviour for primitives: absent ints
        // default to 0 (or caller-supplied fallback). This is what
        // encoding/json does, and accweb relies on it.
        return fallback;
    }
    return readInt32(obj[key], p);
}

double reqDouble(const Json::Value& obj, const char* key,
                 const std::string& parentPath, double fallback = 0.0)
{
    const std::string p = joinPath(parentPath, key);
    if (!obj.isMember(key) || !isPresent(obj[key])) {
        return fallback;
    }
    return readDouble(obj[key], p);
}

bool reqBool(const Json::Value& obj, const char* key,
             const std::string& parentPath, bool fallback = false)
{
    const std::string p = joinPath(parentPath, key);
    if (!obj.isMember(key) || !isPresent(obj[key])) {
        return fallback;
    }
    return readBool(obj[key], p);
}

std::string reqString(const Json::Value& obj, const char* key,
                      const std::string& parentPath,
                      const std::string& fallback = {})
{
    const std::string p = joinPath(parentPath, key);
    if (!obj.isMember(key) || !isPresent(obj[key])) {
        return fallback;
    }
    return readString(obj[key], p);
}

// ---------- Optional field readers ----------

std::optional<int32_t> optInt32(const Json::Value& obj, const char* key,
                                const std::string& parentPath)
{
    if (!obj.isMember(key) || !isPresent(obj[key])) {
        return std::nullopt;
    }
    return readInt32(obj[key], joinPath(parentPath, key));
}

std::optional<std::string> optString(const Json::Value& obj, const char* key,
                                     const std::string& parentPath)
{
    if (!obj.isMember(key) || !isPresent(obj[key])) {
        return std::nullopt;
    }
    return readString(obj[key], joinPath(parentPath, key));
}

// ---------- Setters (used by toJson) ----------

template <typename T>
void setOptional(Json::Value& obj, const char* key, const std::optional<T>& v)
{
    if (!v.has_value()) {
        return;  // omitempty: don't even add the key
    }
    obj[key] = *v;
}

// Explicit overload for std::optional<int32_t> — Json::Value's operator=
// resolves int32_t to Int and that works, but we want to be unambiguous.
void setOptional(Json::Value& obj, const char* key,
                 const std::optional<int32_t>& v)
{
    if (!v.has_value()) {
        return;
    }
    obj[key] = static_cast<Json::Int>(*v);
}

void setOptional(Json::Value& obj, const char* key,
                 const std::optional<std::string>& v)
{
    if (!v.has_value()) {
        return;
    }
    obj[key] = *v;
}

// Require object type (or null -> empty object for round-trip safety).
const Json::Value& requireObject(const Json::Value& v,
                                 const std::string& path)
{
    if (v.isNull()) {
        // Treat top-level null as an empty object so callers can
        // round-trip a freshly-default-constructed struct.
        static const Json::Value emptyObj(Json::objectValue);
        return emptyObj;
    }
    if (!v.isObject()) {
        fail(path, "expected JSON object");
    }
    return v;
}

}  // namespace

// ---------- ConfigurationConfig ----------

Json::Value toJson(const ConfigurationConfig& c)
{
    Json::Value j(Json::objectValue);
    j["configVersion"]   = static_cast<Json::Int>(c.configVersion);
    j["udpPort"]         = static_cast<Json::Int>(c.udpPort);
    j["tcpPort"]         = static_cast<Json::Int>(c.tcpPort);
    j["maxConnections"]  = static_cast<Json::Int>(c.maxConnections);
    j["registerToLobby"] = static_cast<Json::Int>(c.registerToLobby);
    j["lanDiscovery"]    = static_cast<Json::Int>(c.lanDiscovery);
    j["publicIP"]        = c.publicIP;
    return j;
}

ConfigurationConfig configurationFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    ConfigurationConfig c;
    c.configVersion   = reqInt32(obj, "configVersion", "", 1);
    c.udpPort         = reqInt32(obj, "udpPort", "");
    c.tcpPort         = reqInt32(obj, "tcpPort", "");
    c.maxConnections  = reqInt32(obj, "maxConnections", "");
    c.registerToLobby = reqInt32(obj, "registerToLobby", "");
    c.lanDiscovery    = reqInt32(obj, "lanDiscovery", "");
    c.publicIP        = reqString(obj, "publicIP", "");
    return c;
}

// ---------- SettingsConfig ----------

Json::Value toJson(const SettingsConfig& c)
{
    Json::Value j(Json::objectValue);
    j["configVersion"]              = static_cast<Json::Int>(c.configVersion);
    j["serverName"]                 = c.serverName;
    j["password"]                   = c.password;
    j["adminPassword"]              = c.adminPassword;
    j["spectatorPassword"]          = c.spectatorPassword;
    j["trackMedalsRequirement"]     = static_cast<Json::Int>(c.trackMedalsRequirement);
    j["safetyRatingRequirement"]    = static_cast<Json::Int>(c.safetyRatingRequirement);
    j["racecraftRatingRequirement"] = static_cast<Json::Int>(c.racecraftRatingRequirement);
    j["ignorePrematureDisconnects"] = static_cast<Json::Int>(c.ignorePrematureDisconnects);
    j["dumpLeaderboards"]           = static_cast<Json::Int>(c.dumpLeaderboards);
    j["isRaceLocked"]               = static_cast<Json::Int>(c.isRaceLocked);
    j["randomizeTrackWhenEmpty"]    = static_cast<Json::Int>(c.randomizeTrackWhenEmpty);
    j["maxCarSlots"]                = static_cast<Json::Int>(c.maxCarSlots);
    j["centralEntryListPath"]       = c.centralEntryListPath;
    j["shortFormationLap"]          = static_cast<Json::Int>(c.shortFormationLap);
    j["allowAutoDQ"]                = static_cast<Json::Int>(c.allowAutoDQ);
    j["dumpEntryList"]              = static_cast<Json::Int>(c.dumpEntryList);
    j["formationLapType"]           = static_cast<Json::Int>(c.formationLapType);
    j["carGroup"]                   = c.carGroup;
    return j;
}

SettingsConfig settingsFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    SettingsConfig c;
    c.configVersion              = reqInt32(obj, "configVersion", "", 1);
    c.serverName                 = reqString(obj, "serverName", "");
    c.password                   = reqString(obj, "password", "");
    c.adminPassword              = reqString(obj, "adminPassword", "");
    c.spectatorPassword          = reqString(obj, "spectatorPassword", "");
    c.trackMedalsRequirement     = reqInt32(obj, "trackMedalsRequirement", "");
    c.safetyRatingRequirement    = reqInt32(obj, "safetyRatingRequirement", "", -1);
    c.racecraftRatingRequirement = reqInt32(obj, "racecraftRatingRequirement", "", -1);
    c.ignorePrematureDisconnects = reqInt32(obj, "ignorePrematureDisconnects", "", 1);
    c.dumpLeaderboards           = reqInt32(obj, "dumpLeaderboards", "");
    c.isRaceLocked               = reqInt32(obj, "isRaceLocked", "", 1);
    c.randomizeTrackWhenEmpty    = reqInt32(obj, "randomizeTrackWhenEmpty", "");
    c.maxCarSlots                = reqInt32(obj, "maxCarSlots", "");
    c.centralEntryListPath       = reqString(obj, "centralEntryListPath", "");
    c.shortFormationLap          = reqInt32(obj, "shortFormationLap", "");
    c.allowAutoDQ                = reqInt32(obj, "allowAutoDQ", "", 1);
    c.dumpEntryList              = reqInt32(obj, "dumpEntryList", "");
    c.formationLapType           = reqInt32(obj, "formationLapType", "", 3);
    c.carGroup                   = reqString(obj, "carGroup", "");
    return c;
}

// ---------- SessionSettings + EventConfig ----------

Json::Value toJson(const SessionSettings& s)
{
    Json::Value j(Json::objectValue);
    j["hourOfDay"]              = static_cast<Json::Int>(s.hourOfDay);
    j["dayOfWeekend"]           = static_cast<Json::Int>(s.dayOfWeekend);
    j["timeMultiplier"]         = static_cast<Json::Int>(s.timeMultiplier);
    j["sessionType"]            = s.sessionType;
    j["sessionDurationMinutes"] = static_cast<Json::Int>(s.sessionDurationMinutes);
    return j;
}

SessionSettings sessionSettingsFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    SessionSettings s;
    s.hourOfDay              = reqInt32(obj, "hourOfDay", "");
    s.dayOfWeekend           = reqInt32(obj, "dayOfWeekend", "");
    s.timeMultiplier         = reqInt32(obj, "timeMultiplier", "");
    s.sessionType            = reqString(obj, "sessionType", "");
    s.sessionDurationMinutes = reqInt32(obj, "sessionDurationMinutes", "");
    return s;
}

Json::Value toJson(const EventConfig& c)
{
    Json::Value j(Json::objectValue);
    j["configVersion"]             = static_cast<Json::Int>(c.configVersion);
    j["track"]                     = c.track;
    j["preRaceWaitingTimeSeconds"] = static_cast<Json::Int>(c.preRaceWaitingTimeSeconds);
    j["sessionOverTimeSeconds"]    = static_cast<Json::Int>(c.sessionOverTimeSeconds);
    j["ambientTemp"]               = static_cast<Json::Int>(c.ambientTemp);
    setOptional(j, "trackTemp", c.trackTemp);
    j["cloudLevel"]                = c.cloudLevel;
    j["rain"]                      = c.rain;
    j["weatherRandomness"]         = static_cast<Json::Int>(c.weatherRandomness);

    Json::Value sessions(Json::arrayValue);
    for (const auto& s : c.sessions) {
        sessions.append(toJson(s));
    }
    j["sessions"] = sessions;

    j["metaData"]                      = c.metaData;
    j["postQualySeconds"]              = static_cast<Json::Int>(c.postQualySeconds);
    j["postRaceSeconds"]               = static_cast<Json::Int>(c.postRaceSeconds);
    j["simracerWeatherConditions"]     = static_cast<Json::Int>(c.simracerWeatherConditions);
    j["isFixedConditionQualification"] = static_cast<Json::Int>(c.isFixedConditionQualification);
    return j;
}

EventConfig eventFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    EventConfig c;
    c.configVersion             = reqInt32(obj, "configVersion", "", 1);
    c.track                     = reqString(obj, "track", "");
    c.preRaceWaitingTimeSeconds = reqInt32(obj, "preRaceWaitingTimeSeconds", "");
    c.sessionOverTimeSeconds    = reqInt32(obj, "sessionOverTimeSeconds", "");
    c.ambientTemp               = reqInt32(obj, "ambientTemp", "");
    c.trackTemp                 = optInt32(obj, "trackTemp", "");
    c.cloudLevel                = reqDouble(obj, "cloudLevel", "");
    c.rain                      = reqDouble(obj, "rain", "");
    c.weatherRandomness         = reqInt32(obj, "weatherRandomness", "");

    if (obj.isMember("sessions") && isPresent(obj["sessions"])) {
        const auto& arr = obj["sessions"];
        if (!arr.isArray()) {
            fail("sessions", "expected JSON array");
        }
        c.sessions.reserve(arr.size());
        for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
            c.sessions.push_back(sessionSettingsFromJson(arr[i]));
        }
    }

    c.metaData                      = reqString(obj, "metaData", "");
    c.postQualySeconds              = reqInt32(obj, "postQualySeconds", "");
    c.postRaceSeconds               = reqInt32(obj, "postRaceSeconds", "");
    c.simracerWeatherConditions     = reqInt32(obj, "simracerWeatherConditions", "");
    c.isFixedConditionQualification = reqInt32(obj, "isFixedConditionQualification", "");
    return c;
}

// ---------- EventRulesConfig ----------

Json::Value toJson(const EventRulesConfig& c)
{
    Json::Value j(Json::objectValue);
    j["configVersion"]                        = static_cast<Json::Int>(c.configVersion);
    j["qualifyStandingType"]                  = static_cast<Json::Int>(c.qualifyStandingType);
    j["pitWindowLengthSec"]                   = static_cast<Json::Int>(c.pitWindowLengthSec);
    j["driverStintTimeSec"]                   = static_cast<Json::Int>(c.driverStintTimeSec);
    j["mandatoryPitstopCount"]                = static_cast<Json::Int>(c.mandatoryPitstopCount);
    j["maxTotalDrivingTime"]                  = static_cast<Json::Int>(c.maxTotalDrivingTime);
    j["maxDriversCount"]                      = static_cast<Json::Int>(c.maxDriversCount);
    j["isRefuellingAllowedInRace"]            = c.isRefuellingAllowedInRace;
    j["isRefuellingTimeFixed"]                = c.isRefuellingTimeFixed;
    j["isMandatoryPitstopRefuellingRequired"] = c.isMandatoryPitstopRefuellingRequired;
    j["isMandatoryPitstopTyreChangeRequired"] = c.isMandatoryPitstopTyreChangeRequired;
    j["isMandatoryPitstopSwapDriverRequired"] = c.isMandatoryPitstopSwapDriverRequired;
    j["tyreSetCount"]                         = static_cast<Json::Int>(c.tyreSetCount);
    return j;
}

EventRulesConfig eventRulesFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    EventRulesConfig c;
    c.configVersion                        = reqInt32(obj, "configVersion", "", 1);
    c.qualifyStandingType                  = reqInt32(obj, "qualifyStandingType", "", 1);
    c.pitWindowLengthSec                   = reqInt32(obj, "pitWindowLengthSec", "", -1);
    c.driverStintTimeSec                   = reqInt32(obj, "driverStintTimeSec", "", -1);
    c.mandatoryPitstopCount                = reqInt32(obj, "mandatoryPitstopCount", "");
    c.maxTotalDrivingTime                  = reqInt32(obj, "maxTotalDrivingTime", "", -1);
    c.maxDriversCount                      = reqInt32(obj, "maxDriversCount", "", 1);
    c.isRefuellingAllowedInRace            = reqBool(obj, "isRefuellingAllowedInRace", "", true);
    c.isRefuellingTimeFixed                = reqBool(obj, "isRefuellingTimeFixed", "");
    c.isMandatoryPitstopRefuellingRequired = reqBool(obj, "isMandatoryPitstopRefuellingRequired", "");
    c.isMandatoryPitstopTyreChangeRequired = reqBool(obj, "isMandatoryPitstopTyreChangeRequired", "");
    c.isMandatoryPitstopSwapDriverRequired = reqBool(obj, "isMandatoryPitstopSwapDriverRequired", "");
    c.tyreSetCount                         = reqInt32(obj, "tyreSetCount", "", 50);
    return c;
}

// ---------- DriverSettings + EntrySettings + EntrylistConfig ----------

Json::Value toJson(const DriverSettings& d)
{
    Json::Value j(Json::objectValue);
    setOptional(j, "firstName",      d.firstName);
    setOptional(j, "lastName",       d.lastName);
    setOptional(j, "shortName",      d.shortName);
    setOptional(j, "driverCategory", d.driverCategory);
    j["playerID"] = d.playerID;
    setOptional(j, "nationality",    d.nationality);
    return j;
}

DriverSettings driverFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    DriverSettings d;
    d.firstName      = optString(obj, "firstName", "");
    d.lastName       = optString(obj, "lastName", "");
    d.shortName      = optString(obj, "shortName", "");
    d.driverCategory = optInt32(obj, "driverCategory", "");
    // playerID is the only truly required field on a driver entry.
    if (!obj.isMember("playerID") || !isPresent(obj["playerID"])) {
        fail("playerID", "required string field is missing");
    }
    d.playerID    = readString(obj["playerID"], "playerID");
    d.nationality = optInt32(obj, "nationality", "");
    return d;
}

Json::Value toJson(const EntrySettings& e)
{
    Json::Value j(Json::objectValue);
    Json::Value drivers(Json::arrayValue);
    for (const auto& d : e.drivers) {
        drivers.append(toJson(d));
    }
    j["drivers"] = drivers;

    setOptional(j, "raceNumber",                e.raceNumber);
    setOptional(j, "forcedCarModel",            e.forcedCarModel);
    j["overrideDriverInfo"] = static_cast<Json::Int>(e.overrideDriverInfo);
    setOptional(j, "isServerAdmin",             e.isServerAdmin);
    setOptional(j, "customCar",                 e.customCar);
    j["overrideCarModelForCustomCar"] = static_cast<Json::Int>(e.overrideCarModelForCustomCar);
    setOptional(j, "ballastKg",                 e.ballastKg);
    setOptional(j, "restrictor",                e.restrictor);
    setOptional(j, "defaultGridPosition",       e.defaultGridPosition);
    return j;
}

EntrySettings entryFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    EntrySettings e;
    if (obj.isMember("drivers") && isPresent(obj["drivers"])) {
        const auto& arr = obj["drivers"];
        if (!arr.isArray()) {
            fail("drivers", "expected JSON array");
        }
        e.drivers.reserve(arr.size());
        for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
            e.drivers.push_back(driverFromJson(arr[i]));
        }
    }
    e.raceNumber                   = optInt32(obj, "raceNumber", "");
    e.forcedCarModel               = optInt32(obj, "forcedCarModel", "");
    e.overrideDriverInfo           = reqInt32(obj, "overrideDriverInfo", "");
    e.isServerAdmin                = optInt32(obj, "isServerAdmin", "");
    e.customCar                    = optString(obj, "customCar", "");
    e.overrideCarModelForCustomCar = reqInt32(obj, "overrideCarModelForCustomCar", "");
    e.ballastKg                    = optInt32(obj, "ballastKg", "");
    e.restrictor                   = optInt32(obj, "restrictor", "");
    e.defaultGridPosition          = optInt32(obj, "defaultGridPosition", "");
    return e;
}

Json::Value toJson(const EntrylistConfig& c)
{
    Json::Value j(Json::objectValue);
    j["configVersion"] = static_cast<Json::Int>(c.configVersion);
    Json::Value entries(Json::arrayValue);
    for (const auto& e : c.entries) {
        entries.append(toJson(e));
    }
    j["entries"]        = entries;
    j["forceEntryList"] = static_cast<Json::Int>(c.forceEntryList);
    return j;
}

EntrylistConfig entrylistFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    EntrylistConfig c;
    c.configVersion = reqInt32(obj, "configVersion", "", 1);
    if (obj.isMember("entries") && isPresent(obj["entries"])) {
        const auto& arr = obj["entries"];
        if (!arr.isArray()) {
            fail("entries", "expected JSON array");
        }
        c.entries.reserve(arr.size());
        for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
            try {
                c.entries.push_back(entryFromJson(arr[i]));
            } catch (const JsonSchemaError& ex) {
                // Re-throw with array-index context.
                throw JsonSchemaError(
                    std::string("entries") + "[" + std::to_string(i) + "]: "
                    + ex.what());
            }
        }
    }
    c.forceEntryList = reqInt32(obj, "forceEntryList", "");
    return c;
}

// ---------- AssistRulesConfig ----------

Json::Value toJson(const AssistRulesConfig& c)
{
    Json::Value j(Json::objectValue);
    j["configVersion"]            = static_cast<Json::Int>(c.configVersion);
    j["stabilityControlLevelMax"] = static_cast<Json::Int>(c.stabilityControlLevelMax);
    j["disableAutosteer"]         = static_cast<Json::Int>(c.disableAutosteer);
    j["disableAutoLights"]        = static_cast<Json::Int>(c.disableAutoLights);
    j["disableAutoWiper"]         = static_cast<Json::Int>(c.disableAutoWiper);
    j["disableAutoEngineStart"]   = static_cast<Json::Int>(c.disableAutoEngineStart);
    j["disableAutoPitLimiter"]    = static_cast<Json::Int>(c.disableAutoPitLimiter);
    j["disableAutoGear"]          = static_cast<Json::Int>(c.disableAutoGear);
    j["disableAutoClutch"]        = static_cast<Json::Int>(c.disableAutoClutch);
    j["disableIdealLine"]         = static_cast<Json::Int>(c.disableIdealLine);
    return j;
}

AssistRulesConfig assistRulesFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    AssistRulesConfig c;
    c.configVersion            = reqInt32(obj, "configVersion", "", 1);
    c.stabilityControlLevelMax = reqInt32(obj, "stabilityControlLevelMax", "", 100);
    c.disableAutosteer         = reqInt32(obj, "disableAutosteer", "");
    c.disableAutoLights        = reqInt32(obj, "disableAutoLights", "");
    c.disableAutoWiper         = reqInt32(obj, "disableAutoWiper", "");
    c.disableAutoEngineStart   = reqInt32(obj, "disableAutoEngineStart", "");
    c.disableAutoPitLimiter    = reqInt32(obj, "disableAutoPitLimiter", "");
    c.disableAutoGear          = reqInt32(obj, "disableAutoGear", "");
    c.disableAutoClutch        = reqInt32(obj, "disableAutoClutch", "");
    c.disableIdealLine         = reqInt32(obj, "disableIdealLine", "");
    return c;
}

// ---------- BopEntry + BopConfig ----------

Json::Value toJson(const BopEntry& b)
{
    Json::Value j(Json::objectValue);
    j["track"]      = b.track;
    j["carModel"]   = static_cast<Json::Int>(b.carModel);
    j["ballastKg"]  = static_cast<Json::Int>(b.ballastKg);
    j["restrictor"] = static_cast<Json::Int>(b.restrictor);
    return j;
}

BopEntry bopEntryFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    BopEntry b;
    b.track      = reqString(obj, "track", "");
    b.carModel   = reqInt32(obj, "carModel", "");
    b.ballastKg  = reqInt32(obj, "ballastKg", "");
    b.restrictor = reqInt32(obj, "restrictor", "");
    return b;
}

Json::Value toJson(const BopConfig& c)
{
    Json::Value j(Json::objectValue);
    j["configVersion"] = static_cast<Json::Int>(c.configVersion);
    Json::Value entries(Json::arrayValue);
    for (const auto& e : c.entries) {
        entries.append(toJson(e));
    }
    j["entries"] = entries;
    return j;
}

BopConfig bopFromJson(const Json::Value& v)
{
    const auto& obj = requireObject(v, "");
    BopConfig c;
    c.configVersion = reqInt32(obj, "configVersion", "", 1);
    if (obj.isMember("entries") && isPresent(obj["entries"])) {
        const auto& arr = obj["entries"];
        if (!arr.isArray()) {
            fail("entries", "expected JSON array");
        }
        c.entries.reserve(arr.size());
        for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
            c.entries.push_back(bopEntryFromJson(arr[i]));
        }
    }
    return c;
}

}  // namespace acc::instance
