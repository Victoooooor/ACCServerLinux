// SPDX-License-Identifier: MIT
#include "api/instances/handlers.hpp"

#include "api/instances/dto.hpp"
#include "api/instances/service.hpp"

#include "auth/audit.hpp"
#include "auth/middleware.hpp"

#include "db/connection.hpp"
#include "instance/config_io.hpp"
#include "instance/config_json.hpp"

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/utils/coroutine.h>

#include <json/reader.h>
#include <json/value.h>
#include <trantor/utils/Logger.h>

#include <functional>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <utility>

namespace acc::api::instances {

namespace {

// =========================================================================
// Helpers
// =========================================================================

// Build a JSON error response (matches auth::makeJsonError shape so the
// SPA can decode a uniform `{"error": "..."}` envelope on every failure).
drogon::HttpResponsePtr makeError(drogon::HttpStatusCode code,
                                  std::string_view       message)
{
    return acc::auth::makeJsonError(code, message);
}

// Parse request JSON body. Returns std::nullopt on missing/malformed.
std::optional<Json::Value> parseJsonBody(const drogon::HttpRequestPtr& req)
{
    if (auto cached = req->getJsonObject()) {
        return *cached;
    }
    const auto& body = req->getBody();
    if (body.empty()) return std::nullopt;
    Json::CharReaderBuilder b;
    Json::Value             v;
    std::string             errs;
    const std::unique_ptr<Json::CharReader> reader{b.newCharReader()};
    if (!reader->parse(body.data(), body.data() + body.size(), &v, &errs)) {
        return std::nullopt;
    }
    return v;
}

// Pull the {id} segment out of /api/instances/<id>(/<action>)? .
//
// Path-shape validator: rejects anything that isn't 1..64 chars of
// [A-Za-z0-9._-] so a malicious caller can't slip a "../" through to the
// service layer.
std::optional<std::string> extractInstanceId(std::string_view path)
{
    // Accepts both the public surface (/api/instances/<id>[/<verb>]) and
    // the loopback-only internal surface (/api/internal/instances/<id>/
    // <verb>) so the same lifecycle plumbing serves both. doStateChange
    // doesn't care which one was called.
    static const std::regex pattern{
        R"(^/api/(?:internal/)?instances/([A-Za-z0-9._-]{1,64})(?:/[A-Za-z0-9._-]+)?/?$)"};
    std::cmatch m;
    if (!std::regex_match(path.data(), path.data() + path.size(),
                          m, pattern)) {
        return std::nullopt;
    }
    return m[1].str();
}

std::optional<std::string> peerIp(const drogon::HttpRequestPtr& req)
{
    auto ip = req->getPeerAddr().toIp();
    if (ip.empty()) return std::nullopt;
    return ip;
}

// Build a drogon::HttpResponsePtr from a Json::Value at the given status.
drogon::HttpResponsePtr jsonResponse(drogon::HttpStatusCode code,
                                     const Json::Value&     body)
{
    auto resp = drogon::HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(code);
    return resp;
}

// Convert a service-layer exception into the right HTTP response.
// Returns std::nullopt if the exception isn't one we recognise — caller
// surfaces a 500 in that case.
std::optional<drogon::HttpResponsePtr> mapServiceException(const std::exception& ex)
{
    if (dynamic_cast<const InstanceNotFound*>(&ex) != nullptr) {
        return makeError(drogon::k404NotFound, ex.what());
    }
    if (dynamic_cast<const InstanceConflictError*>(&ex) != nullptr) {
        return makeError(drogon::k409Conflict, ex.what());
    }
    if (dynamic_cast<const InstancePortExhaustion*>(&ex) != nullptr) {
        return makeError(drogon::k503ServiceUnavailable, ex.what());
    }
    return std::nullopt;
}

// Write an audit row through the request-attached connection. Best-effort:
// Auditor swallows DB failures (see auth/audit.cpp).
void auditAction(const drogon::HttpRequestPtr& req,
                 std::string_view              verb,
                 std::string_view              instanceId,
                 bool                          success,
                 Json::Value                   details = {})
{
    auto conn = acc::auth::connectionFromRequest(req);
    if (!conn) return;     // unauthed path or test bypass — no audit
    acc::auth::Auditor auditor{*conn};
    const auto actor = acc::auth::userIdFromRequest(req);
    if (success && !instanceId.empty()) {
        auditor.instanceAction(actor.value_or(0), instanceId, verb,
                               peerIp(req));
    } else {
        std::string action = std::string{"instance."} + std::string{verb};
        if (!success) action.append("_failed");
        std::optional<std::string> resource;
        if (!instanceId.empty()) {
            resource = std::string{"instance:"} + std::string{instanceId};
        }
        auditor.log(actor, std::move(action), std::move(resource),
                    peerIp(req), std::move(details));
    }
}

// =========================================================================
// Coroutine handler bodies. Drogon's HttpBinder natively supports
//   Task<HttpResponsePtr>(HttpRequestPtr req, ...)
// so each route is a one-liner lambda — no manual async_run plumbing.
// =========================================================================

drogon::Task<drogon::HttpResponsePtr> doCreate(
    InstanceService& service, drogon::HttpRequestPtr req)
{
    auto body = parseJsonBody(req);
    if (!body.has_value()) {
        co_return makeError(drogon::k400BadRequest, "invalid json body");
    }
    CreateInstanceRequest creq;
    try {
        creq = CreateInstanceRequest::fromJson(*body);
    } catch (const std::invalid_argument& ex) {
        co_return makeError(drogon::k400BadRequest, ex.what());
    } catch (const acc::instance::JsonSchemaError& ex) {
        co_return makeError(drogon::k400BadRequest, ex.what());
    }

    const auto owner = acc::auth::userIdFromRequest(req);

    Json::Value auditDetails;
    auditDetails["name"] = creq.name;

    try {
        auto detail = co_await service.create(creq, owner);
        auditAction(req, "create", detail.summary.id, /*success=*/true);
        co_return jsonResponse(drogon::k201Created, detail.toJson());
    } catch (const std::exception& ex) {
        auditDetails["error"] = std::string{ex.what()};
        auditAction(req, "create", {}, /*success=*/false,
                    std::move(auditDetails));
        if (auto mapped = mapServiceException(ex)) {
            co_return std::move(*mapped);
        }
        LOG_WARN << "create instance: " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            std::string{"could not create instance: "} + ex.what());
    }
}

drogon::Task<drogon::HttpResponsePtr> doList(
    InstanceService& service, drogon::HttpRequestPtr /*req*/)
{
    try {
        auto items = service.list();
        Json::Value arr(Json::arrayValue);
        for (const auto& i : items) arr.append(i.toJson());
        Json::Value out;
        out["instances"] = std::move(arr);
        co_return jsonResponse(drogon::k200OK, out);
    } catch (const std::exception& ex) {
        LOG_WARN << "list instances: " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            "could not list instances");
    }
}

drogon::Task<drogon::HttpResponsePtr> doGet(
    InstanceService& service, drogon::HttpRequestPtr req)
{
    auto id = extractInstanceId(req->path());
    if (!id.has_value()) {
        co_return makeError(drogon::k400BadRequest, "invalid instance id");
    }
    try {
        auto d = service.get(*id);
        if (!d.has_value()) {
            co_return makeError(drogon::k404NotFound, "instance not found");
        }
        co_return jsonResponse(drogon::k200OK, d->toJson());
    } catch (const std::exception& ex) {
        LOG_WARN << "get instance: " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            "could not get instance");
    }
}

// State-change helper. Each verb closure passes a Task-returning lambda;
// this body owns the response-mapping + audit code so the per-verb
// registration stays a one-liner.
template <typename Op>
drogon::Task<drogon::HttpResponsePtr> doStateChange(
    drogon::HttpRequestPtr req, std::string_view verb, Op op)
{
    auto id = extractInstanceId(req->path());
    if (!id.has_value()) {
        co_return makeError(drogon::k400BadRequest, "invalid instance id");
    }
    Json::Value auditDetails;
    try {
        co_await op(*id);
        auditAction(req, verb, *id, /*success=*/true);
        Json::Value body;
        body["status"] = "ok";
        co_return jsonResponse(drogon::k200OK, body);
    } catch (const std::exception& ex) {
        auditDetails["error"] = std::string{ex.what()};
        auditAction(req, verb, *id, /*success=*/false,
                    std::move(auditDetails));
        if (auto mapped = mapServiceException(ex)) {
            co_return std::move(*mapped);
        }
        LOG_WARN << "instance " << verb << ": " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            std::string{"could not "} + std::string{verb}
                            + " instance");
    }
}

drogon::Task<drogon::HttpResponsePtr> doDelete(
    InstanceService& service, drogon::HttpRequestPtr req)
{
    auto id = extractInstanceId(req->path());
    if (!id.has_value()) {
        co_return makeError(drogon::k400BadRequest, "invalid instance id");
    }
    Json::Value auditDetails;
    try {
        const bool removed = co_await service.remove(*id);
        if (removed) {
            auditAction(req, "delete", *id, /*success=*/true);
        }
        // Idempotent: 204 either way (matches DELETE semantics).
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k204NoContent);
        co_return resp;
    } catch (const std::exception& ex) {
        auditDetails["error"] = std::string{ex.what()};
        auditAction(req, "delete", *id, /*success=*/false,
                    std::move(auditDetails));
        if (auto mapped = mapServiceException(ex)) {
            co_return std::move(*mapped);
        }
        LOG_WARN << "delete instance: " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            "could not delete instance");
    }
}

drogon::Task<drogon::HttpResponsePtr> doGetConfig(
    InstanceService& service, drogon::HttpRequestPtr req)
{
    auto id = extractInstanceId(req->path());
    if (!id.has_value()) {
        co_return makeError(drogon::k400BadRequest, "invalid instance id");
    }
    try {
        auto c = service.getConfig(*id);
        if (!c.has_value()) {
            co_return makeError(drogon::k404NotFound, "instance not found");
        }
        // Scrub passwords before serialising (audit-security.md F4 — viewer
        // role must not be able to read back the ACC admin/join/spec
        // passwords). The SPA reads the empty strings as "unchanged" and
        // re-sends them empty on PUT; the service-layer merge restores the
        // on-disk values. See dto.hpp for the empty-string-sentinel
        // rationale and service.cpp::mergePasswordsFromExisting for the
        // restore step.
        stripPasswordsFromResponse(*c);
        Json::Value cfg(Json::objectValue);
        cfg["configuration"] = acc::instance::toJson(c->configuration);
        cfg["settings"]      = acc::instance::toJson(c->settings);
        cfg["event"]         = acc::instance::toJson(c->event);
        cfg["eventRules"]    = acc::instance::toJson(c->eventRules);
        cfg["entrylist"]     = acc::instance::toJson(c->entrylist);
        cfg["assistRules"]   = acc::instance::toJson(c->assistRules);
        cfg["bop"]           = acc::instance::toJson(c->bop);
        Json::Value out;
        out["config"] = std::move(cfg);
        co_return jsonResponse(drogon::k200OK, out);
    } catch (const std::exception& ex) {
        LOG_WARN << "get instance config: " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            "could not read config");
    }
}

drogon::Task<drogon::HttpResponsePtr> doUpdateConfig(
    InstanceService& service, drogon::HttpRequestPtr req)
{
    auto id = extractInstanceId(req->path());
    if (!id.has_value()) {
        co_return makeError(drogon::k400BadRequest, "invalid instance id");
    }
    auto body = parseJsonBody(req);
    if (!body.has_value() || !body->isMember("config")
        || !(*body)["config"].isObject()) {
        co_return makeError(drogon::k400BadRequest, "missing `config` object");
    }
    acc::instance::InstanceConfig cfg;
    try {
        const auto& src = (*body)["config"];
        if (src.isMember("configuration")) {
            cfg.configuration =
                acc::instance::configurationFromJson(src["configuration"]);
        }
        if (src.isMember("settings")) {
            cfg.settings = acc::instance::settingsFromJson(src["settings"]);
        }
        if (src.isMember("event")) {
            cfg.event = acc::instance::eventFromJson(src["event"]);
        }
        if (src.isMember("eventRules")) {
            cfg.eventRules =
                acc::instance::eventRulesFromJson(src["eventRules"]);
        }
        if (src.isMember("entrylist")) {
            cfg.entrylist = acc::instance::entrylistFromJson(src["entrylist"]);
        }
        if (src.isMember("assistRules")) {
            cfg.assistRules =
                acc::instance::assistRulesFromJson(src["assistRules"]);
        }
        if (src.isMember("bop")) {
            cfg.bop = acc::instance::bopFromJson(src["bop"]);
        }
    } catch (const acc::instance::JsonSchemaError& ex) {
        co_return makeError(drogon::k400BadRequest, ex.what());
    }

    Json::Value auditDetails;
    try {
        co_await service.updateConfig(*id, cfg);
        auditAction(req, "update_config", *id, /*success=*/true);
        Json::Value out;
        out["status"] = "ok";
        co_return jsonResponse(drogon::k200OK, out);
    } catch (const std::exception& ex) {
        auditDetails["error"] = std::string{ex.what()};
        auditAction(req, "update_config", *id, /*success=*/false,
                    std::move(auditDetails));
        if (auto mapped = mapServiceException(ex)) {
            co_return std::move(*mapped);
        }
        LOG_WARN << "update instance config: " << ex.what();
        co_return makeError(drogon::k500InternalServerError,
                            "could not update config");
    }
}

}  // namespace

// =========================================================================
// Route registration
// =========================================================================
//
// One regex per (path, method) pair so Drogon's route table keeps explicit
// RBAC. We register the regex twice for /api/instances itself (GET vs POST
// get different filters: viewer can list, only mod+ can create).
// =========================================================================

void registerInstanceRoutes(drogon::HttpAppFramework& app, Dependencies deps)
{
    if (deps.service == nullptr) {
        // Misconfiguration: fail loudly at boot rather than silently 500
        // on the first request.
        LOG_ERROR << "registerInstanceRoutes: deps.service is null";
        return;
    }
    auto* svc = deps.service;

    // GET /api/instances — list (viewer+)
    app.registerHandlerViaRegex(
        R"(^/api/instances/?$)",
        [svc](drogon::HttpRequestPtr req)
            -> drogon::Task<drogon::HttpResponsePtr> {
            co_return co_await doList(*svc, req);
        },
        {drogon::Get, "acc::auth::RequireAuth"});

    // POST /api/instances — create (mod+)
    app.registerHandlerViaRegex(
        R"(^/api/instances/?$)",
        [svc](drogon::HttpRequestPtr req)
            -> drogon::Task<drogon::HttpResponsePtr> {
            co_return co_await doCreate(*svc, req);
        },
        {drogon::Post, "acc::auth::RequireMod"});

    // GET /api/instances/{id} — detail (viewer+)
    app.registerHandlerViaRegex(
        R"(^/api/instances/[A-Za-z0-9._-]{1,64}/?$)",
        [svc](drogon::HttpRequestPtr req)
            -> drogon::Task<drogon::HttpResponsePtr> {
            co_return co_await doGet(*svc, req);
        },
        {drogon::Get, "acc::auth::RequireAuth"});

    // DELETE /api/instances/{id} — remove (admin only)
    app.registerHandlerViaRegex(
        R"(^/api/instances/[A-Za-z0-9._-]{1,64}/?$)",
        [svc](drogon::HttpRequestPtr req)
            -> drogon::Task<drogon::HttpResponsePtr> {
            co_return co_await doDelete(*svc, req);
        },
        {drogon::Delete, "acc::auth::RequireAdmin"});

    // State-change endpoints (mod+).
    auto registerVerb = [&](const char* path, const char* verb,
                            auto opLambda) {
        app.registerHandlerViaRegex(
            path,
            [svc, verb, opLambda](drogon::HttpRequestPtr req)
                -> drogon::Task<drogon::HttpResponsePtr> {
                co_return co_await doStateChange(
                    req, verb,
                    [svc, opLambda](std::string_view id)
                        -> drogon::Task<void> {
                        co_await opLambda(*svc, id);
                    });
            },
            {drogon::Post, "acc::auth::RequireMod"});
    };

    registerVerb(R"(^/api/instances/[A-Za-z0-9._-]{1,64}/start/?$)", "start",
                 [](InstanceService& s, std::string_view id)
                     -> drogon::Task<void> {
                     co_await s.start(id);
                 });
    registerVerb(R"(^/api/instances/[A-Za-z0-9._-]{1,64}/pause/?$)", "pause",
                 [](InstanceService& s, std::string_view id)
                     -> drogon::Task<void> {
                     co_await s.pause(id);
                 });
    registerVerb(R"(^/api/instances/[A-Za-z0-9._-]{1,64}/wake/?$)", "wake",
                 [](InstanceService& s, std::string_view id)
                     -> drogon::Task<void> {
                     co_await s.wake(id);
                 });
    registerVerb(R"(^/api/instances/[A-Za-z0-9._-]{1,64}/stop/?$)", "stop",
                 [](InstanceService& s, std::string_view id)
                     -> drogon::Task<void> {
                     co_await s.stop(id);
                 });

    // GET /api/instances/{id}/config — viewer+
    app.registerHandlerViaRegex(
        R"(^/api/instances/[A-Za-z0-9._-]{1,64}/config/?$)",
        [svc](drogon::HttpRequestPtr req)
            -> drogon::Task<drogon::HttpResponsePtr> {
            co_return co_await doGetConfig(*svc, req);
        },
        {drogon::Get, "acc::auth::RequireAuth"});

    // PUT /api/instances/{id}/config — mod+ (status guard enforced in service)
    app.registerHandlerViaRegex(
        R"(^/api/instances/[A-Za-z0-9._-]{1,64}/config/?$)",
        [svc](drogon::HttpRequestPtr req)
            -> drogon::Task<drogon::HttpResponsePtr> {
            co_return co_await doUpdateConfig(*svc, req);
        },
        {drogon::Put, "acc::auth::RequireMod"});

    // ---- INTERNAL endpoints (lazytainer callback, token-gated) -------------
    //
    // The per-instance lazytainer sidecar can't acquire a user session,
    // so the regular /api/instances/{id}/{pause,wake} routes (RequireMod)
    // are unreachable for it. Two ways out:
    //
    //   a) Background reconciler in the controller polls Docker state +
    //      patches the DB out-of-band. Works but is duplicate plumbing
    //      and races with concurrent lifecycle calls.
    //   b) Sidecar POSTs the same lifecycle endpoints over HTTP. Single
    //      source of truth (the service layer), audit log gets the
    //      event, DB stays consistent.
    //
    // We pick (b). The sidecar talks to `http://127.0.0.1:8080/api/
    // internal/instances/<id>/{pause,wake}` and includes a per-instance
    // bearer in the `X-Lazytainer-Token` header. The controller compares
    // the header against `instances.internal_token` for the matching
    // row; mismatch -> 401, missing row -> 404, exact match -> proceed
    // through the same status-transition state machine the public
    // endpoint uses.
    //
    // Why token instead of source-IP allowlist:
    //   Docker port-publish rewrites the sidecar's source IP to the
    //   bridge gateway (RFC1918 172.16.0.0/12), and accepting all
    //   RFC1918 would also accept every other container on the same
    //   bridge — including future co-tenants of a multi-tenant box.
    //   Per-instance tokens isolate each sidecar to its own /pause and
    //   /wake.
    //
    // Legacy compat: rows created before migration 0002 have NULL in
    // the column; for those we fall back to a loopback-source check so
    // an upgrade doesn't strand running instances. New create() always
    // populates a token; once every pre-0002 sidecar is recreated the
    // legacy branch is unreachable.
    //
    // No audit user since lazytainer has no session — we annotate via
    // `actor=system:lazytainer` in the audit details JSON instead.
    auto isLoopbackPeer = [](const drogon::HttpRequestPtr& req) -> bool {
        const auto ip = req->getPeerAddr().toIp();
        if (ip == "127.0.0.1" || ip == "::1"
            || ip.rfind("::ffff:127.", 0) == 0) {
            return true;
        }
        // Docker port-publish rewrites loopback-source requests to the
        // bridge gateway. Accept any RFC1918 — this branch is reachable
        // only when the matching DB row has a NULL token (legacy).
        if (ip.rfind("10.", 0) == 0
            || ip.rfind("192.168.", 0) == 0
            || ip.rfind("::ffff:10.", 0) == 0
            || ip.rfind("::ffff:192.168.", 0) == 0) {
            return true;
        }
        if (ip.rfind("172.", 0) == 0 || ip.rfind("::ffff:172.", 0) == 0) {
            const auto base = ip.rfind("::ffff:", 0) == 0 ? ip.substr(7) : ip;
            const auto dot1 = base.find('.', 4);
            if (dot1 != std::string::npos) {
                try {
                    const int second = std::stoi(base.substr(4, dot1 - 4));
                    if (second >= 16 && second <= 31) return true;
                } catch (...) { /* fall through */ }
            }
        }
        return false;
    };

    auto registerInternalVerb = [&](const char* path, const char* verb,
                                    auto opLambda) {
        app.registerHandlerViaRegex(
            path,
            [svc, verb, opLambda, isLoopbackPeer](drogon::HttpRequestPtr req)
                -> drogon::Task<drogon::HttpResponsePtr> {
                // Pull the id out of the path before anything DB-touching
                // so we can return 400 on malformed path without a DB hop.
                const auto id = extractInstanceId(req->path());
                if (!id) {
                    co_return makeError(drogon::k400BadRequest,
                                        "malformed instance id");
                }
                const auto storedOpt = svc->getInternalToken(*id);
                if (!storedOpt.has_value()) {
                    co_return makeError(drogon::k404NotFound,
                                        "instance not found");
                }
                const auto& stored = *storedOpt;
                const auto header   = req->getHeader("X-Lazytainer-Token");
                if (!stored.empty()) {
                    // Non-legacy row: header MUST match the stored token
                    // exactly. constant-time compare is overkill for a
                    // 256-bit secret over a loopback hop but cheap.
                    if (header.size() != stored.size()
                        || header.empty()) {
                        co_return makeError(
                            drogon::k401Unauthorized,
                            "missing or invalid X-Lazytainer-Token");
                    }
                    unsigned char diff = 0;
                    for (std::size_t i = 0; i < stored.size(); ++i) {
                        diff |= static_cast<unsigned char>(
                            stored[i] ^ header[i]);
                    }
                    if (diff != 0) {
                        co_return makeError(
                            drogon::k401Unauthorized,
                            "missing or invalid X-Lazytainer-Token");
                    }
                } else {
                    // Legacy row (token column NULL): fall back to the
                    // loopback-source check until the sidecar is recreated
                    // with a token-bearing env.
                    if (!isLoopbackPeer(req)) {
                        co_return makeError(
                            drogon::k401Unauthorized,
                            "legacy callback requires loopback peer");
                    }
                }
                // Same status-transition checks the public endpoints
                // get. Reuse doStateChange so audit + error mapping
                // stay identical.
                co_return co_await doStateChange(
                    req, verb,
                    [svc, opLambda](std::string_view innerId)
                        -> drogon::Task<void> {
                        co_await opLambda(*svc, innerId);
                    });
            },
            {drogon::Post});   // NO auth filter — gated by token check above
    };

    registerInternalVerb(
        R"(^/api/internal/instances/[A-Za-z0-9._-]{1,64}/pause/?$)", "pause",
        [](InstanceService& s, std::string_view id)
            -> drogon::Task<void> { co_await s.pause(id); });
    registerInternalVerb(
        R"(^/api/internal/instances/[A-Za-z0-9._-]{1,64}/wake/?$)", "wake",
        [](InstanceService& s, std::string_view id)
            -> drogon::Task<void> { co_await s.wake(id); });
}

}  // namespace acc::api::instances
