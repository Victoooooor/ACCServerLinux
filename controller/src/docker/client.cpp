// SPDX-License-Identifier: Apache-2.0
//
// Implementation of acc::docker::Client. See client.hpp for the contract.
//
// Section map:
//   1. URL / query helpers
//   2. JSON serialization (free functions, one per request struct)
//   3. JSON deserialization (one per response struct)
//   4. HTTP plumbing (request build, error mapping)
//   5. Public method bodies
//   6. Log-stream frame parser (LogStreamParser)

#include "docker/client.hpp"

#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/utils/coroutine.h>

#include <json/json.h>
#include <json/value.h>
#include <json/writer.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace acc::docker {

// =========================================================================
// 1. URL / query helpers
// =========================================================================
namespace {

// Percent-encode a value for use in a URL query string. Only the un-reserved
// set per RFC 3986 is passed through; everything else is %XX. We avoid
// drogon::utils::urlEncode here because it has subtly different rules around
// '+' (form-encoding) that bite us when emitting Docker's filters= JSON.
std::string urlEncode(std::string_view v)
{
    static constexpr std::string_view kUnreserved =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~";

    std::string out;
    out.reserve(v.size());
    for (const char raw : v) {
        const auto c = static_cast<unsigned char>(raw);
        if (kUnreserved.find(static_cast<char>(c)) != std::string_view::npos) {
            out.push_back(static_cast<char>(c));
        } else {
            constexpr char kHex[] = "0123456789ABCDEF";
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// Build "/<apiVersion><pathSuffix>" — Docker's REST paths are version-prefixed.
std::string makePath(std::string_view apiVersion, std::string_view suffix)
{
    std::string p;
    p.reserve(1 + apiVersion.size() + suffix.size());
    p.push_back('/');
    p.append(apiVersion);
    p.append(suffix);
    return p;
}

// Serialize a Json::Value to a compact string (no pretty whitespace).
std::string toCompactJson(const Json::Value& v)
{
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    b["commentStyle"] = "None";
    return Json::writeString(b, v);
}

// =========================================================================
// 2. JSON serialization (request -> Json::Value)
// =========================================================================

Json::Value toJson(const PortBinding& pb)
{
    Json::Value j(Json::objectValue);
    j["HostIp"]   = pb.hostIp;
    j["HostPort"] = pb.hostPort;
    return j;
}

Json::Value toJson(const VolumeMount& m)
{
    Json::Value j(Json::objectValue);
    j["Source"]   = m.source;
    j["Target"]   = m.target;
    j["Type"]     = m.type;
    j["ReadOnly"] = m.readOnly;
    return j;
}

Json::Value toJson(const ContainerLogConfig& lc)
{
    Json::Value j(Json::objectValue);
    j["Type"] = lc.driver;
    Json::Value opts(Json::objectValue);
    for (const auto& [k, v] : lc.opts) opts[k] = v;
    j["Config"] = std::move(opts);
    return j;
}

Json::Value toJson(const RestartPolicy& rp)
{
    Json::Value j(Json::objectValue);
    j["Name"]              = rp.name;
    j["MaximumRetryCount"] = rp.maximumRetryCount;
    return j;
}

Json::Value toJson(const ContainerCreateSpec& s)
{
    Json::Value j(Json::objectValue);

    // ---- Config-level fields ----
    j["Image"] = s.image;

    if (!s.cmd.empty()) {
        Json::Value cmd(Json::arrayValue);
        for (const auto& a : s.cmd) cmd.append(a);
        j["Cmd"] = std::move(cmd);
    }

    if (!s.env.empty()) {
        Json::Value env(Json::arrayValue);
        for (const auto& e : s.env) env.append(e);
        j["Env"] = std::move(env);
    }

    if (s.workingDir) j["WorkingDir"] = *s.workingDir;
    if (s.user)       j["User"]       = *s.user;

    if (!s.labels.empty()) {
        Json::Value labels(Json::objectValue);
        for (const auto& [k, v] : s.labels) labels[k] = v;
        j["Labels"] = std::move(labels);
    }

    if (!s.exposedPorts.empty()) {
        Json::Value ep(Json::objectValue);
        for (const auto& p : s.exposedPorts) {
            // Docker requires the value to be an empty object: `{}`.
            ep[p.toKey()] = Json::Value(Json::objectValue);
        }
        j["ExposedPorts"] = std::move(ep);
    }

    // Healthcheck override. Setting Test=["NONE"] suppresses the image's
    // HEALTHCHECK for this container only. See the field comment in
    // types.hpp — keeps `docker pause` from being defeated by exec-based
    // healthchecks on cgroup-v2 hosts (Docker 29, observed 2026-05-23).
    if (s.disableHealthcheck && *s.disableHealthcheck) {
        Json::Value hc(Json::objectValue);
        Json::Value test(Json::arrayValue);
        test.append("NONE");
        hc["Test"] = std::move(test);
        j["Healthcheck"] = std::move(hc);
    }

    // ---- HostConfig (always emit even if empty so the daemon sees us) ----
    Json::Value host(Json::objectValue);

    if (!s.portBindings.empty()) {
        Json::Value pb(Json::objectValue);
        for (const auto& [cport, bindings] : s.portBindings) {
            Json::Value arr(Json::arrayValue);
            for (const auto& b : bindings) arr.append(toJson(b));
            pb[cport.toKey()] = std::move(arr);
        }
        host["PortBindings"] = std::move(pb);
    }

    if (!s.mounts.empty()) {
        Json::Value mounts(Json::arrayValue);
        for (const auto& m : s.mounts) mounts.append(toJson(m));
        host["Mounts"] = std::move(mounts);
    }

    if (s.networkMode)   host["NetworkMode"]  = *s.networkMode;
    if (s.restartPolicy) host["RestartPolicy"] = toJson(*s.restartPolicy);
    if (s.memoryBytes)   host["Memory"]       = static_cast<Json::Int64>(*s.memoryBytes);
    if (s.cpuShares)     host["CpuShares"]    = static_cast<Json::Int64>(*s.cpuShares);
    if (s.nanoCpus)      host["NanoCpus"]     = static_cast<Json::Int64>(*s.nanoCpus);
    if (s.pidsLimit)     host["PidsLimit"]    = static_cast<Json::Int64>(*s.pidsLimit);
    if (s.autoRemove)    host["AutoRemove"]   = *s.autoRemove;
    if (s.logConfig && !s.logConfig->driver.empty()) {
        host["LogConfig"] = toJson(*s.logConfig);
    }

    if (!s.capDrop.empty()) {
        Json::Value caps(Json::arrayValue);
        for (const auto& c : s.capDrop) caps.append(c);
        host["CapDrop"] = std::move(caps);
    }
    if (!s.capAdd.empty()) {
        Json::Value caps(Json::arrayValue);
        for (const auto& c : s.capAdd) caps.append(c);
        host["CapAdd"] = std::move(caps);
    }
    if (!s.securityOpt.empty()) {
        Json::Value so(Json::arrayValue);
        for (const auto& o : s.securityOpt) so.append(o);
        host["SecurityOpt"] = std::move(so);
    }

    if (s.readonlyRootfs) host["ReadonlyRootfs"] = *s.readonlyRootfs;

    if (!s.tmpfs.empty()) {
        Json::Value tmpfs(Json::objectValue);
        for (const auto& [path, opts] : s.tmpfs) tmpfs[path] = opts;
        host["Tmpfs"] = std::move(tmpfs);
    }

    if (!host.empty()) j["HostConfig"] = std::move(host);

    return j;
}

// =========================================================================
// 3. JSON deserialization (Json::Value -> response struct)
// =========================================================================

PortBinding portBindingFromJson(const Json::Value& v)
{
    PortBinding pb;
    if (v.isMember("HostIp"))   pb.hostIp   = v["HostIp"].asString();
    if (v.isMember("HostPort")) pb.hostPort = v["HostPort"].asString();
    return pb;
}

ContainerState stateFromJson(const Json::Value& v)
{
    ContainerState s;
    if (v.isMember("Status"))     s.status     = v["Status"].asString();
    if (v.isMember("Running"))    s.running    = v["Running"].asBool();
    if (v.isMember("Paused"))     s.paused     = v["Paused"].asBool();
    if (v.isMember("Restarting")) s.restarting = v["Restarting"].asBool();
    if (v.isMember("OOMKilled"))  s.oomKilled  = v["OOMKilled"].asBool();
    if (v.isMember("Dead"))       s.dead       = v["Dead"].asBool();
    if (v.isMember("ExitCode"))   s.exitCode   = v["ExitCode"].asInt();
    if (v.isMember("Error"))      s.error      = v["Error"].asString();
    if (v.isMember("StartedAt"))  s.startedAt  = v["StartedAt"].asString();
    if (v.isMember("FinishedAt")) s.finishedAt = v["FinishedAt"].asString();
    return s;
}

NetworkEndpoint endpointFromJson(const Json::Value& v)
{
    NetworkEndpoint e;
    if (v.isMember("IPAddress"))    e.ipAddress    = v["IPAddress"].asString();
    if (v.isMember("MacAddress"))   e.macAddress   = v["MacAddress"].asString();
    if (v.isMember("Gateway"))      e.gateway      = v["Gateway"].asString();
    if (v.isMember("IPPrefixLen"))  e.ipPrefixLen  = v["IPPrefixLen"].asInt();
    return e;
}

NetworkSettings networkSettingsFromJson(const Json::Value& v)
{
    NetworkSettings ns;
    if (v.isMember("Networks") && v["Networks"].isObject()) {
        const auto& nets = v["Networks"];
        for (const auto& name : nets.getMemberNames()) {
            ns.networks.emplace(name, endpointFromJson(nets[name]));
        }
    }
    if (v.isMember("Ports") && v["Ports"].isObject()) {
        const auto& ports = v["Ports"];
        for (const auto& key : ports.getMemberNames()) {
            const auto& arr = ports[key];
            std::vector<PortBinding> list;
            if (arr.isArray()) {
                list.reserve(arr.size());
                for (const auto& item : arr) {
                    list.push_back(portBindingFromJson(item));
                }
            }
            ns.ports.emplace(key, std::move(list));
        }
    }
    return ns;
}

std::unordered_map<std::string, std::string> labelsFromJson(const Json::Value& v)
{
    std::unordered_map<std::string, std::string> out;
    if (v.isObject()) {
        for (const auto& k : v.getMemberNames()) {
            out.emplace(k, v[k].asString());
        }
    }
    return out;
}

ContainerInspectResult inspectFromJson(const Json::Value& v)
{
    ContainerInspectResult r;
    if (v.isMember("Id"))      r.id      = v["Id"].asString();
    if (v.isMember("Name")) {
        // Docker prefixes container names with "/" — strip it for callers.
        std::string n = v["Name"].asString();
        if (!n.empty() && n.front() == '/') n.erase(0, 1);
        r.name = std::move(n);
    }
    if (v.isMember("Image"))   r.image   = v["Image"].asString();
    if (v.isMember("ImageID")) r.imageId = v["ImageID"].asString();   // /json key
    if (v.isMember("Image") && r.imageId.empty()
        && v["Image"].asString().find("sha256:") == 0) {
        r.imageId = v["Image"].asString();
    }
    if (v.isMember("Created")) r.created = v["Created"].asString();
    if (v.isMember("State"))   r.state   = stateFromJson(v["State"]);
    if (v.isMember("NetworkSettings")) {
        r.networkSettings = networkSettingsFromJson(v["NetworkSettings"]);
    }
    if (v.isMember("Config") && v["Config"].isObject()
        && v["Config"].isMember("Labels")) {
        r.labels = labelsFromJson(v["Config"]["Labels"]);
    } else if (v.isMember("Labels")) {
        r.labels = labelsFromJson(v["Labels"]);
    }
    return r;
}

ContainerSummary summaryFromJson(const Json::Value& v)
{
    ContainerSummary s;
    if (v.isMember("Id"))      s.id      = v["Id"].asString();
    if (v.isMember("Image"))   s.image   = v["Image"].asString();
    if (v.isMember("ImageID")) s.imageId = v["ImageID"].asString();
    if (v.isMember("Command")) s.command = v["Command"].asString();
    if (v.isMember("Created")) s.created = v["Created"].asInt64();
    if (v.isMember("Status"))  s.status  = v["Status"].asString();
    if (v.isMember("State"))   s.state   = v["State"].asString();
    if (v.isMember("Names") && v["Names"].isArray()) {
        for (const auto& n : v["Names"]) s.names.push_back(n.asString());
    }
    if (v.isMember("Labels")) s.labels = labelsFromJson(v["Labels"]);
    return s;
}

// =========================================================================
// 4. HTTP plumbing
// =========================================================================

// Map a non-2xx response to the right DockerError subclass and throw.
// Caller's `op` is woven into the message ("createContainer failed: ...")
// for log clarity. Body is preserved verbatim on the exception so the
// caller can extract Docker's `{"message": "..."}` if it wants.
[[noreturn]] void throwForStatus(int status, std::string body, std::string_view op)
{
    std::string msg;
    msg.reserve(op.size() + 32 + body.size());
    msg.append(op);
    msg.append(" failed: HTTP ").append(std::to_string(status));
    if (!body.empty()) {
        msg.append(" — ").append(body.substr(0, std::min<std::size_t>(body.size(), 512)));
    }

    if (status == 404) {
        throw DockerNotFound(std::move(body), msg);
    }
    if (status == 409) {
        throw DockerConflict(std::move(body), msg);
    }
    if (status >= 500 && status < 600) {
        throw DockerServerError(status, std::move(body), msg);
    }
    throw DockerError(status, std::move(body), msg);
}

// Build a properly-shaped HttpRequest. We don't use newHttpJsonRequest
// because it forces a JSON body on the request even for GET/DELETE and
// emits an `Accept: application/json` header that Docker tolerates but
// some debuggable proxies log noisily.
drogon::HttpRequestPtr makeRequest(drogon::HttpMethod method,
                                   const std::string& path,
                                   const std::string& body = {})
{
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(path);
    // Path is already URL-safe (we build it ourselves) — skip encode pass.
    req->setPathEncode(false);
    if (!body.empty()) {
        req->setBody(body);
        req->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    }
    return req;
}

// Convert std::chrono::milliseconds to drogon's double-seconds timeout.
double timeoutSeconds(std::chrono::milliseconds t)
{
    using ms = std::chrono::duration<double, std::milli>;
    return std::chrono::duration_cast<ms>(t).count() / 1000.0;
}

// Build a "since=…&until=…" fragment from a LogOptions instance.
// Output begins with '?' iff at least one parameter is appended.
std::string buildLogQuery(const LogOptions& o)
{
    std::vector<std::pair<std::string, std::string>> kv;
    kv.emplace_back("follow",     o.follow ? "1" : "0");
    kv.emplace_back("stdout",     o.stdoutStream ? "1" : "0");
    kv.emplace_back("stderr",     o.stderrStream ? "1" : "0");
    kv.emplace_back("timestamps", o.timestamps ? "1" : "0");

    auto toEpoch = [](const std::chrono::system_clock::time_point& tp) {
        return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                  tp.time_since_epoch()).count());
    };
    if (o.since) kv.emplace_back("since", toEpoch(*o.since));
    if (o.until) kv.emplace_back("until", toEpoch(*o.until));
    if (o.tail)  kv.emplace_back("tail",  *o.tail);

    std::string q;
    q.push_back('?');
    bool first = true;
    for (const auto& [k, v] : kv) {
        if (!first) q.push_back('&');
        q.append(k).push_back('=');
        q.append(urlEncode(v));
        first = false;
    }
    return q;
}

// Build the `filters=<urlencoded JSON>` fragment for /containers/json.
std::string buildListQuery(const ContainerListFilter& f)
{
    std::string q = "?all=";
    q.append(f.all ? "1" : "0");

    Json::Value filters(Json::objectValue);
    if (f.status) {
        Json::Value arr(Json::arrayValue);
        arr.append(*f.status);
        filters["status"] = std::move(arr);
    }
    if (f.name) {
        Json::Value arr(Json::arrayValue);
        arr.append(*f.name);
        filters["name"] = std::move(arr);
    }
    if (!f.ids.empty()) {
        Json::Value arr(Json::arrayValue);
        for (const auto& id : f.ids) arr.append(id);
        filters["id"] = std::move(arr);
    }
    if (!f.labels.empty()) {
        Json::Value arr(Json::arrayValue);
        for (const auto& [k, v] : f.labels) {
            // Docker's label filter syntax: "key=value" or just "key".
            arr.append(v.empty() ? k : (k + "=" + v));
        }
        filters["label"] = std::move(arr);
    }

    if (!filters.empty()) {
        q.append("&filters=").append(urlEncode(toCompactJson(filters)));
    }
    return q;
}

}  // namespace (internal helpers)

// =========================================================================
// 5. Client member function bodies
// =========================================================================

Client::Client(Config cfg)
    : cfg_(std::move(cfg)) {}

Client::Client(Config cfg, drogon::HttpClientPtr http)
    : cfg_(std::move(cfg)), http_(std::move(http)) {}

Client::Client(Client&&) noexcept            = default;
Client& Client::operator=(Client&&) noexcept = default;
Client::~Client()                            = default;

drogon::HttpClientPtr Client::ensureClient()
{
    if (!http_) {
        if (cfg_.baseUrl.empty()) {
            throw DockerTransportError("Client.baseUrl is empty");
        }
        http_ = drogon::HttpClient::newHttpClient(cfg_.baseUrl);
        if (!http_) {
            throw DockerTransportError(
                "newHttpClient returned null for " + cfg_.baseUrl);
        }
    }
    return http_;
}

namespace {

// Shared send-and-check helper. Returns the response on 2xx; throws the
// appropriate DockerError subclass on anything else. `expected` is purely
// for error-message clarity (e.g. "createContainer").
drogon::Task<drogon::HttpResponsePtr> sendAndCheck(
    drogon::HttpClientPtr client,
    drogon::HttpRequestPtr req,
    double timeoutS,
    std::string_view op)
{
    drogon::HttpResponsePtr resp;
    try {
        resp = co_await client->sendRequestCoro(std::move(req), timeoutS);
    } catch (const drogon::HttpException& e) {
        // Transport-level failures (timeout, connection refused, ...)
        // become DockerTransportError so callers see a single hierarchy.
        throw DockerTransportError(std::string{"HTTP transport error: "}
                                   + e.what());
    } catch (const DockerError&) {
        throw;
    } catch (const std::exception& e) {
        throw DockerTransportError(std::string{"unknown HTTP failure: "}
                                   + e.what());
    }

    if (!resp) {
        throw DockerTransportError(
            std::string{"empty response from "} + std::string{op});
    }
    const int status = static_cast<int>(resp->statusCode());
    if (status < 200 || status >= 300) {
        // 304 (Not Modified) is treated as success at the call site; we
        // never reach here with 304 because the caller maps it before.
        throwForStatus(status, std::string{resp->getBody()}, op);
    }
    co_return resp;
}

}  // namespace

drogon::Task<std::string> Client::ping()
{
    auto client = ensureClient();
    auto req    = makeRequest(drogon::Get, "/_ping");
    auto resp   = co_await sendAndCheck(client, std::move(req),
                                        timeoutSeconds(cfg_.timeout),
                                        "ping");
    co_return std::string{resp->getBody()};
}

drogon::Task<ContainerInspectResult> Client::createContainer(
    const ContainerCreateSpec& spec)
{
    auto client = ensureClient();

    std::string path = makePath(cfg_.apiVersion, "/containers/create");
    if (!spec.name.empty()) {
        path.append("?name=").append(urlEncode(spec.name));
    }

    const std::string body = toCompactJson(toJson(spec));
    auto req  = makeRequest(drogon::Post, path, body);
    auto resp = co_await sendAndCheck(client, std::move(req),
                                      timeoutSeconds(cfg_.timeout),
                                      "createContainer");

    // /create returns { "Id": "...", "Warnings": [...] }. We immediately
    // GET /json so the caller gets a populated state block without a
    // second await.
    std::string id;
    if (auto json = resp->getJsonObject(); json && json->isMember("Id")) {
        id = (*json)["Id"].asString();
    } else {
        // Some socket-proxy configurations rewrite the JSON envelope —
        // fall back to a manual parse of the body to recover the id.
        Json::Reader r;
        Json::Value v;
        if (r.parse(std::string{resp->getBody()}, v) && v.isMember("Id")) {
            id = v["Id"].asString();
        }
    }
    if (id.empty()) {
        throw DockerError(static_cast<int>(resp->statusCode()),
                          std::string{resp->getBody()},
                          "createContainer: response missing Id");
    }

    co_return co_await inspectContainer(id);
}

drogon::Task<void> Client::startContainer(std::string_view id)
{
    auto client = ensureClient();
    auto req = makeRequest(
        drogon::Post,
        makePath(cfg_.apiVersion, "/containers/") + std::string{id} + "/start");

    // Inline the send so we can map 304 -> success (already-started).
    auto resp = co_await client->sendRequestCoro(std::move(req),
                                                 timeoutSeconds(cfg_.timeout));
    if (!resp) throw DockerTransportError("empty response from startContainer");
    const int s = static_cast<int>(resp->statusCode());
    if (s == 204 || s == 304) co_return;
    throwForStatus(s, std::string{resp->getBody()}, "startContainer");
}

drogon::Task<void> Client::stopContainer(std::string_view id,
                                         std::chrono::seconds grace)
{
    auto client = ensureClient();
    std::string path = makePath(cfg_.apiVersion, "/containers/")
                     + std::string{id} + "/stop?t="
                     + std::to_string(grace.count());
    auto req  = makeRequest(drogon::Post, path);

    // stopContainer can block for `grace` seconds while SIGTERM is in
    // flight; bump the per-request timeout accordingly.
    const double t = timeoutSeconds(cfg_.timeout)
                   + static_cast<double>(grace.count());
    auto resp = co_await client->sendRequestCoro(std::move(req), t);
    if (!resp) throw DockerTransportError("empty response from stopContainer");
    const int s = static_cast<int>(resp->statusCode());
    if (s == 204 || s == 304) co_return;
    throwForStatus(s, std::string{resp->getBody()}, "stopContainer");
}

drogon::Task<void> Client::pauseContainer(std::string_view id)
{
    auto client = ensureClient();
    auto req = makeRequest(
        drogon::Post,
        makePath(cfg_.apiVersion, "/containers/") + std::string{id} + "/pause");
    auto resp = co_await sendAndCheck(client, std::move(req),
                                      timeoutSeconds(cfg_.timeout),
                                      "pauseContainer");
    (void)resp;
    co_return;
}

drogon::Task<void> Client::unpauseContainer(std::string_view id)
{
    auto client = ensureClient();
    auto req = makeRequest(
        drogon::Post,
        makePath(cfg_.apiVersion, "/containers/") + std::string{id} + "/unpause");
    auto resp = co_await sendAndCheck(client, std::move(req),
                                      timeoutSeconds(cfg_.timeout),
                                      "unpauseContainer");
    (void)resp;
    co_return;
}

drogon::Task<void> Client::removeContainer(std::string_view id, bool force)
{
    auto client = ensureClient();
    std::string path = makePath(cfg_.apiVersion, "/containers/")
                     + std::string{id} + (force ? "?force=1" : "?force=0");
    auto req  = makeRequest(drogon::Delete, path);
    auto resp = co_await sendAndCheck(client, std::move(req),
                                      timeoutSeconds(cfg_.timeout),
                                      "removeContainer");
    (void)resp;
    co_return;
}

drogon::Task<ContainerInspectResult> Client::inspectContainer(std::string_view id)
{
    auto client = ensureClient();
    auto req = makeRequest(
        drogon::Get,
        makePath(cfg_.apiVersion, "/containers/") + std::string{id} + "/json");
    auto resp = co_await sendAndCheck(client, std::move(req),
                                      timeoutSeconds(cfg_.timeout),
                                      "inspectContainer");

    Json::Value v;
    if (auto json = resp->getJsonObject(); json) {
        v = *json;
    } else {
        Json::Reader r;
        if (!r.parse(std::string{resp->getBody()}, v)) {
            throw DockerError(static_cast<int>(resp->statusCode()),
                              std::string{resp->getBody()},
                              "inspectContainer: malformed JSON in response");
        }
    }
    co_return inspectFromJson(v);
}

drogon::Task<std::vector<ContainerSummary>> Client::listContainers(
    const ContainerListFilter& filter)
{
    auto client = ensureClient();
    auto req = makeRequest(
        drogon::Get,
        makePath(cfg_.apiVersion, "/containers/json") + buildListQuery(filter));
    auto resp = co_await sendAndCheck(client, std::move(req),
                                      timeoutSeconds(cfg_.timeout),
                                      "listContainers");

    Json::Value v;
    if (auto json = resp->getJsonObject(); json) {
        v = *json;
    } else {
        Json::Reader r;
        if (!r.parse(std::string{resp->getBody()}, v)) {
            throw DockerError(static_cast<int>(resp->statusCode()),
                              std::string{resp->getBody()},
                              "listContainers: malformed JSON in response");
        }
    }
    std::vector<ContainerSummary> out;
    if (v.isArray()) {
        out.reserve(v.size());
        for (const auto& item : v) out.push_back(summaryFromJson(item));
    }
    co_return out;
}

drogon::Task<void> Client::streamLogs(
    std::string_view id,
    const LogOptions& opts,
    std::function<void(int stream, std::string_view chunk)> onChunk)
{
    auto client = ensureClient();
    std::string path = makePath(cfg_.apiVersion, "/containers/")
                     + std::string{id} + "/logs"
                     + buildLogQuery(opts);
    auto req = makeRequest(drogon::Get, path);

    // For follow=true streams we disable the per-request timeout (0 == off
    // in drogon's HttpClient API). For one-shot reads we keep the
    // configured timeout — Docker should respond promptly for those.
    //
    // KNOWN LIMITATION: drogon::HttpClient in this version delivers the
    // full response body in one shot rather than chunk-by-chunk, so
    // streamLogs() effectively reads everything the daemon has emitted
    // by the time the connection closes and then dispatches frames. For
    // long-running follow=true sessions a streaming response API is
    // required — tracked as a follow-up task. The framing parser
    // (LogStreamParser) is already chunk-safe, so swapping the transport
    // later is the only change needed.
    const double t = opts.follow ? 0.0 : timeoutSeconds(cfg_.timeout);
    auto resp = co_await sendAndCheck(client, std::move(req), t, "streamLogs");

    LogStreamParser parser;
    parser.feed(resp->getBody(), [&onChunk](int stream, std::string_view p) {
        onChunk(stream, p);
    });
    co_return;
}

// =========================================================================
// 6. LogStreamParser — Docker's 8-byte-header multiplexed log framing
// =========================================================================
//
// Frame layout (network byte order):
//
//     0                   1                   2                   3
//     0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//    | stream  |     reserved (0)    |        payload length         |
//    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//    |                         payload (N bytes)                     |
//    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
// The parser is a tiny state machine: append incoming bytes to `buf_`,
// then in a loop check whether enough bytes are buffered for the header
// + payload of the current frame. Emit the payload via callback, drop
// the consumed bytes, repeat. Bail when fewer than (header + payload)
// bytes remain.

std::size_t LogStreamParser::feed(std::string_view bytes,
                                  const FrameCallback& cb)
{
    buf_.append(bytes.data(), bytes.size());
    std::size_t emitted = 0;
    std::size_t consumed = 0;

    while (true) {
        if (buf_.size() - consumed < 8) break;  // header not yet complete

        const unsigned char* h =
            reinterpret_cast<const unsigned char*>(buf_.data() + consumed);
        const int stream = static_cast<int>(h[0]);

        // Big-endian 32-bit length. Bit-shift directly so we don't depend
        // on htons / endian.h availability across platforms.
        const std::uint32_t len =
            (static_cast<std::uint32_t>(h[4]) << 24) |
            (static_cast<std::uint32_t>(h[5]) << 16) |
            (static_cast<std::uint32_t>(h[6]) << 8)  |
            (static_cast<std::uint32_t>(h[7]));

        if (buf_.size() - consumed - 8 < len) break;  // payload incomplete

        const char* payloadStart = buf_.data() + consumed + 8;
        cb(stream, std::string_view{payloadStart, len});
        ++emitted;
        consumed += 8 + len;
    }

    if (consumed > 0) {
        // Drop the consumed prefix. erase() rather than substr+swap to
        // keep the allocator at a single in-place compaction.
        buf_.erase(0, consumed);
    }
    return emitted;
}

}  // namespace acc::docker
