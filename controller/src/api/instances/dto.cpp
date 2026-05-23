// SPDX-License-Identifier: Apache-2.0

#include "api/instances/dto.hpp"

#include "instance/config_json.hpp"

#include <json/value.h>

#include <cstdint>
#include <stdexcept>
#include <string>

namespace acc::api::instances {

namespace {

// Tiny field-extraction helpers. We deliberately don't share the
// instance::JsonSchemaError exception type — that one is reserved for
// config-shape errors. API-layer DTO errors use std::invalid_argument
// because the handler maps it to 400 explicitly, no other catch site
// needs to discriminate.
[[noreturn]] void fail(const std::string& field, const std::string& reason)
{
    throw std::invalid_argument("invalid `" + field + "`: " + reason);
}

std::string reqString(const Json::Value& obj, const char* key)
{
    if (!obj.isMember(key) || !obj[key].isString()) {
        fail(key, "expected string");
    }
    return obj[key].asString();
}

const Json::Value& reqObject(const Json::Value& obj, const char* key)
{
    if (!obj.isMember(key) || !obj[key].isObject()) {
        fail(key, "expected object");
    }
    return obj[key];
}

}  // namespace

// ---------------------------------------------------------------------------
// CreateInstanceRequest
// ---------------------------------------------------------------------------

Json::Value CreateInstanceRequest::toJson() const
{
    Json::Value j(Json::objectValue);
    j["name"]   = name;
    j["config"] = acc::instance::toJson(config.configuration);
    // Nest the full config under a `config` envelope. We render one key per
    // file rather than dumping the seven JSON shapes verbatim so an SPA can
    // diff individual files without re-walking the entire payload.
    Json::Value cfg(Json::objectValue);
    cfg["configuration"] = acc::instance::toJson(config.configuration);
    cfg["settings"]      = acc::instance::toJson(config.settings);
    cfg["event"]         = acc::instance::toJson(config.event);
    cfg["eventRules"]    = acc::instance::toJson(config.eventRules);
    cfg["entrylist"]     = acc::instance::toJson(config.entrylist);
    cfg["assistRules"]   = acc::instance::toJson(config.assistRules);
    cfg["bop"]           = acc::instance::toJson(config.bop);
    j["config"] = std::move(cfg);

    if (idleTimeoutSeconds.has_value()) {
        j["idleTimeoutSeconds"] = *idleTimeoutSeconds;
    } else {
        j["idleTimeoutSeconds"] = Json::Value();   // explicit null
    }
    if (pollRateSeconds.has_value()) {
        j["pollRateSeconds"] = *pollRateSeconds;
    } else {
        j["pollRateSeconds"] = Json::Value();
    }
    return j;
}

CreateInstanceRequest CreateInstanceRequest::fromJson(const Json::Value& v)
{
    if (!v.isObject()) fail("(root)", "expected object");

    CreateInstanceRequest req;
    req.name = reqString(v, "name");
    if (req.name.empty()) fail("name", "must be non-empty");

    const auto& cfg = reqObject(v, "config");

    // Each sub-config is optional in the request — callers can post a
    // partial config and rely on struct defaults for the missing keys.
    // Settings is the practical floor (server name must be set), but the
    // DTO layer doesn't enforce that — service.create() does, after
    // composing the request with config-on-disk fallbacks.
    if (cfg.isMember("configuration")) {
        req.config.configuration =
            acc::instance::configurationFromJson(cfg["configuration"]);
    }
    if (cfg.isMember("settings")) {
        req.config.settings = acc::instance::settingsFromJson(cfg["settings"]);
    }
    if (cfg.isMember("event")) {
        req.config.event = acc::instance::eventFromJson(cfg["event"]);
    }
    if (cfg.isMember("eventRules")) {
        req.config.eventRules =
            acc::instance::eventRulesFromJson(cfg["eventRules"]);
    }
    if (cfg.isMember("entrylist")) {
        req.config.entrylist =
            acc::instance::entrylistFromJson(cfg["entrylist"]);
    }
    if (cfg.isMember("assistRules")) {
        req.config.assistRules =
            acc::instance::assistRulesFromJson(cfg["assistRules"]);
    }
    if (cfg.isMember("bop")) {
        req.config.bop = acc::instance::bopFromJson(cfg["bop"]);
    }

    if (v.isMember("idleTimeoutSeconds") && !v["idleTimeoutSeconds"].isNull()) {
        if (!v["idleTimeoutSeconds"].isIntegral()) {
            fail("idleTimeoutSeconds", "expected integer");
        }
        const auto raw = v["idleTimeoutSeconds"].asInt64();
        if (raw < 0 || raw > 86400 * 7) {
            // Cap at one week — anything longer is almost certainly a
            // configuration error, and lazytainer treats absurd values
            // as "never sleep" which silently breaks idle-pause.
            fail("idleTimeoutSeconds", "must be in [0, 604800]");
        }
        req.idleTimeoutSeconds = static_cast<int>(raw);
    }

    if (v.isMember("pollRateSeconds") && !v["pollRateSeconds"].isNull()) {
        if (!v["pollRateSeconds"].isIntegral()) {
            fail("pollRateSeconds", "expected integer");
        }
        const auto raw = v["pollRateSeconds"].asInt64();
        // 1s floor — anything lower wastes CPU on dense hosts without
        // measurable UX gain (ACC's connect retry is per ~2s).
        // 300s ceiling — beyond that, every first-driver connect would
        // time out before the wake fires.
        if (raw < 1 || raw > 300) {
            fail("pollRateSeconds", "must be in [1, 300]");
        }
        req.pollRateSeconds = static_cast<int>(raw);
    }

    return req;
}

// ---------------------------------------------------------------------------
// InstanceSummary
// ---------------------------------------------------------------------------

Json::Value InstanceSummary::toJson() const
{
    Json::Value j(Json::objectValue);
    j["id"]        = id;
    j["name"]      = name;
    j["status"]    = status;
    j["udpPort"]   = static_cast<Json::UInt>(udpPort);
    j["tcpPort"]   = static_cast<Json::UInt>(tcpPort);
    j["createdAt"] = static_cast<Json::Int64>(createdAt);
    if (ownerUsername.has_value()) {
        j["ownerUsername"] = *ownerUsername;
    } else {
        j["ownerUsername"] = Json::Value();   // explicit null
    }
    return j;
}

InstanceSummary InstanceSummary::fromJson(const Json::Value& v)
{
    if (!v.isObject()) fail("(root)", "expected object");

    InstanceSummary s;
    s.id     = reqString(v, "id");
    s.name   = reqString(v, "name");
    s.status = reqString(v, "status");
    if (!v.isMember("udpPort") || !v["udpPort"].isIntegral()) {
        fail("udpPort", "expected integer");
    }
    s.udpPort = static_cast<std::uint16_t>(v["udpPort"].asUInt());
    if (!v.isMember("tcpPort") || !v["tcpPort"].isIntegral()) {
        fail("tcpPort", "expected integer");
    }
    s.tcpPort = static_cast<std::uint16_t>(v["tcpPort"].asUInt());
    if (!v.isMember("createdAt") || !v["createdAt"].isIntegral()) {
        fail("createdAt", "expected integer");
    }
    s.createdAt = v["createdAt"].asInt64();
    if (v.isMember("ownerUsername") && !v["ownerUsername"].isNull()) {
        if (!v["ownerUsername"].isString()) {
            fail("ownerUsername", "expected string or null");
        }
        s.ownerUsername = v["ownerUsername"].asString();
    }
    return s;
}

// ---------------------------------------------------------------------------
// InstanceDetail
// ---------------------------------------------------------------------------

Json::Value InstanceDetail::toJson() const
{
    Json::Value j = summary.toJson();   // start from the summary shape

    // Scrub the three settings passwords before serialising. We work on a
    // local copy so the in-memory struct is unchanged for any caller that
    // might inspect it after toJson (tests do this). See dto.hpp for the
    // rationale behind the empty-string sentinel choice.
    acc::instance::InstanceConfig safeCfg = config;
    stripPasswordsFromResponse(safeCfg);

    // Render config as a single nested object — mirrors the request shape.
    Json::Value cfg(Json::objectValue);
    cfg["configuration"] = acc::instance::toJson(safeCfg.configuration);
    cfg["settings"]      = acc::instance::toJson(safeCfg.settings);
    cfg["event"]         = acc::instance::toJson(safeCfg.event);
    cfg["eventRules"]    = acc::instance::toJson(safeCfg.eventRules);
    cfg["entrylist"]     = acc::instance::toJson(safeCfg.entrylist);
    cfg["assistRules"]   = acc::instance::toJson(safeCfg.assistRules);
    cfg["bop"]           = acc::instance::toJson(safeCfg.bop);
    j["config"] = std::move(cfg);

    if (containerId.has_value()) {
        j["containerId"] = *containerId;
    } else {
        j["containerId"] = Json::Value();
    }
    if (sidecarContainerId.has_value()) {
        j["sidecarContainerId"] = *sidecarContainerId;
    } else {
        j["sidecarContainerId"] = Json::Value();
    }
    return j;
}

InstanceDetail InstanceDetail::fromJson(const Json::Value& v)
{
    InstanceDetail d;
    d.summary = InstanceSummary::fromJson(v);
    const auto& cfg = reqObject(v, "config");
    if (cfg.isMember("configuration")) {
        d.config.configuration =
            acc::instance::configurationFromJson(cfg["configuration"]);
    }
    if (cfg.isMember("settings")) {
        d.config.settings = acc::instance::settingsFromJson(cfg["settings"]);
    }
    if (cfg.isMember("event")) {
        d.config.event = acc::instance::eventFromJson(cfg["event"]);
    }
    if (cfg.isMember("eventRules")) {
        d.config.eventRules =
            acc::instance::eventRulesFromJson(cfg["eventRules"]);
    }
    if (cfg.isMember("entrylist")) {
        d.config.entrylist =
            acc::instance::entrylistFromJson(cfg["entrylist"]);
    }
    if (cfg.isMember("assistRules")) {
        d.config.assistRules =
            acc::instance::assistRulesFromJson(cfg["assistRules"]);
    }
    if (cfg.isMember("bop")) {
        d.config.bop = acc::instance::bopFromJson(cfg["bop"]);
    }
    if (v.isMember("containerId") && !v["containerId"].isNull()) {
        if (!v["containerId"].isString()) {
            fail("containerId", "expected string or null");
        }
        d.containerId = v["containerId"].asString();
    }
    if (v.isMember("sidecarContainerId") && !v["sidecarContainerId"].isNull()) {
        if (!v["sidecarContainerId"].isString()) {
            fail("sidecarContainerId", "expected string or null");
        }
        d.sidecarContainerId = v["sidecarContainerId"].asString();
    }
    return d;
}

// ---------------------------------------------------------------------------
// Password scrubbing for response shaping
// ---------------------------------------------------------------------------

void stripPasswordsFromResponse(acc::instance::InstanceConfig& cfg)
{
    // Empty string is the "leave current value alone" sentinel on the
    // request side too — see merge logic in service.cpp::updateConfig.
    cfg.settings.password.clear();
    cfg.settings.adminPassword.clear();
    cfg.settings.spectatorPassword.clear();
}

void stripPasswordsFromResponse(InstanceDetail& detail)
{
    stripPasswordsFromResponse(detail.config);
}

}  // namespace acc::api::instances
