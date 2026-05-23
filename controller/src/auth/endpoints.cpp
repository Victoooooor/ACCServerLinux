// SPDX-License-Identifier: Apache-2.0

#include "auth/endpoints.hpp"

#include "auth/audit.hpp"
#include "auth/middleware.hpp"
#include "auth/password.hpp"
#include "auth/rate_limit.hpp"
#include "auth/session.hpp"
#include "auth/totp.hpp"
#include "db/connection.hpp"
#include "db/repositories/audit_repo.hpp"
#include "db/repositories/login_attempts_repo.hpp"
#include "db/repositories/sessions_repo.hpp"
#include "db/repositories/users_repo.hpp"

#include <drogon/Cookie.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>

#include <json/reader.h>
#include <json/value.h>
#include <trantor/utils/Logger.h>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace acc::auth {

namespace {

// --- shared helpers -------------------------------------------------------

// Parse a JSON request body into Json::Value. Returns std::nullopt on
// missing/empty body or parse failure. Drogon caches a parsed body when
// the Content-Type is application/json; we use that path first, falling
// back to raw body parsing for callers that omit the content-type.
std::optional<Json::Value> parseJsonBody(const drogon::HttpRequestPtr& req)
{
    if (auto cached = req->getJsonObject()) {
        return *cached;
    }
    // Fallback parse for non-application/json content types.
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

std::optional<std::string> peerIp(const drogon::HttpRequestPtr& req)
{
    // peerAddr is a trantor::InetAddress. toIp() returns the bare IP string.
    const auto& addr = req->getPeerAddr();
    auto        ip   = addr.toIp();
    if (ip.empty()) return std::nullopt;
    return ip;
}

std::optional<std::string> userAgent(const drogon::HttpRequestPtr& req)
{
    const auto& h = req->getHeader("User-Agent");
    if (h.empty()) return std::nullopt;
    return h;
}

// Username validation: 3..64 chars, [A-Za-z0-9._-] only. Conservative;
// expand only if we hit real-world friction.
bool isValidUsername(std::string_view s)
{
    if (s.size() < 3 || s.size() > 64) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Password policy: ≥12 chars. Length is the single best predictor of
// resistance to brute force; complexity rules add user friction with
// negligible security benefit (and push users to predictable patterns).
bool isValidPassword(std::string_view s)
{
    return s.size() >= 12 && s.size() <= 256;
}

// Path-parameter extractor for "/api/users/{id}/..." family. Drogon's
// pattern-bound handlers receive named params as trailing function args
// when you use placeholders — but registerHandler with full path uses
// only positional `{1}`-style captures. We get the id by simple regex
// on the path so the route declarations stay self-documenting and the
// registration path doesn't have to thread placeholder variadics through
// every handler signature.
std::optional<int64_t> extractUserIdFromPath(std::string_view path)
{
    static const std::regex pattern{
        R"(^/api/users/(\d+)(?:/[^/]*)?/?$)"};
    std::cmatch m;
    if (!std::regex_match(path.data(), path.data() + path.size(),
                          m, pattern)) {
        return std::nullopt;
    }
    try {
        return std::stoll(m[1].str());
    } catch (...) {
        return std::nullopt;
    }
}

// Build a Drogon Cookie with all the security attributes we want for
// the session token. Centralised so /login and /logout agree exactly on
// the attribute set (Set-Cookie + an expiry-zero clear are otherwise
// trivial to keep out of sync).
drogon::Cookie makeSessionCookie(std::string value,
                                 int          maxAgeSeconds,
                                 bool         secure)
{
    drogon::Cookie c{std::string{kSessionCookieName}, std::move(value)};
    c.setHttpOnly(true);                     // F5/F7 hygiene — no JS access
    c.setSecure(secure);                     // TLS-only in production
    c.setSameSite(drogon::Cookie::SameSite::kStrict);  // CSRF defence
    c.setPath("/");
    c.setMaxAge(maxAgeSeconds);              // 0 == session, <0 == clear
    return c;
}

// Build a "clear me" cookie — same name/path/security as the live cookie
// but with maxAge=0 and empty value, so a compliant browser drops it.
drogon::Cookie makeClearedSessionCookie(bool secure)
{
    drogon::Cookie c{std::string{kSessionCookieName}, ""};
    c.setHttpOnly(true);
    c.setSecure(secure);
    c.setSameSite(drogon::Cookie::SameSite::kStrict);
    c.setPath("/");
    c.setMaxAge(0);   // browsers treat 0 as expire-immediately
    return c;
}

Json::Value userToJson(const acc::db::User& u)
{
    Json::Value j;
    j["id"]           = static_cast<Json::Int64>(u.id);
    j["username"]     = u.username;
    j["role"]         = std::string{acc::db::roleToString(u.role)};
    j["totpEnabled"]  = u.totpSecret.has_value() && !u.totpSecret->empty();
    j["createdAt"]    = static_cast<Json::Int64>(u.createdAt);
    if (u.lastLogin.has_value()) {
        j["lastLogin"] = static_cast<Json::Int64>(*u.lastLogin);
    } else {
        j["lastLogin"] = Json::Value{};   // null
    }
    return j;
}

// --- pending TOTP enrolment store ---------------------------------------
//
// Why an in-memory map (not the DB)?
//   The pending secret is a transient artefact: it lives between the
//   /api/me/totp/enroll call (which mints + returns it to the client for
//   QR rendering) and the /api/me/totp/confirm call (which verifies the
//   client typed in a working code, *then* persists it to users.totp_secret).
//   Persisting it before confirmation would leave half-set state in the
//   DB on disk if the client never finishes the flow — a perfectly valid
//   secret that no one has the QR for.
//
// Eviction:
//   Each entry carries an expiry (10 min from creation). takePending()
//   silently drops expired entries; enroll() also opportunistically GCs
//   the whole map before inserting. The map is keyed by user id, so a
//   user that calls /enroll twice gets the second secret (overwriting
//   the first — the previous QR becomes unusable, which is the correct
//   security behaviour: only one in-flight enrolment per account).
//
// Threading:
//   Single mutex around the map. Lookups are O(1) amortised and contention
//   is negligible (every operation runs once per user per enrolment).
struct PendingEnrol {
    std::string secret;            // base32-encoded; never logged
    int64_t     expiresAt{0};      // unix epoch seconds
};

std::mutex                                       g_pendingMu;
std::unordered_map<int64_t, PendingEnrol>        g_pendingByUser;

// 10 minutes — enough time for the user to scan a QR and type a code,
// short enough that an abandoned enrolment can't sit forever.
constexpr int64_t kPendingTtlSec = 10 * 60;

void pendingGcLocked(int64_t now)
{
    for (auto it = g_pendingByUser.begin(); it != g_pendingByUser.end(); ) {
        if (it->second.expiresAt <= now) {
            // Best-effort wipe before drop. Secret strings are small (32
            // chars); the std::string's destructor will release the
            // underlying buffer, but we overwrite first to reduce the
            // window during which a freed heap chunk still holds bytes.
            std::fill(it->second.secret.begin(), it->second.secret.end(), '\0');
            it = g_pendingByUser.erase(it);
        } else {
            ++it;
        }
    }
}

void putPending(int64_t userId, std::string secret, int64_t now)
{
    std::lock_guard lock{g_pendingMu};
    pendingGcLocked(now);
    PendingEnrol p;
    p.secret    = std::move(secret);
    p.expiresAt = now + kPendingTtlSec;
    g_pendingByUser[userId] = std::move(p);
}

std::optional<std::string> takePending(int64_t userId, int64_t now)
{
    std::lock_guard lock{g_pendingMu};
    pendingGcLocked(now);
    auto it = g_pendingByUser.find(userId);
    if (it == g_pendingByUser.end()) return std::nullopt;
    if (it->second.expiresAt <= now) {
        g_pendingByUser.erase(it);
        return std::nullopt;
    }
    std::string s = it->second.secret;
    // Note: we leave the entry intact so a failed confirm doesn't lose
    // the secret — the user can retry typing the code without re-enrolling.
    return s;
}

void clearPending(int64_t userId)
{
    std::lock_guard lock{g_pendingMu};
    auto it = g_pendingByUser.find(userId);
    if (it == g_pendingByUser.end()) return;
    std::fill(it->second.secret.begin(), it->second.secret.end(), '\0');
    g_pendingByUser.erase(it);
}

// --- endpoint implementations -------------------------------------------
//
// All endpoint handlers are free functions that close over a shared
// EndpointDeps via shared_ptr capture. The "shared_ptr to deps" pattern
// keeps the registered std::function objects small while letting deps
// outlive any individual request (the registration captures it by value).

struct HandlerCtx {
    std::shared_ptr<EndpointDeps> deps;
};

// POST /api/login
void handleLogin(const HandlerCtx&                                   ctx,
                 const drogon::HttpRequestPtr&                        req,
                 std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = ctx.deps->connectionFactory();
    if (!conn) {
        cb(makeJsonError(drogon::k500InternalServerError, "db unavailable"));
        return;
    }

    Auditor          auditor{*conn};
    LoginRateLimiter limiter{*conn, ctx.deps->rateLimit};
    SessionManager   sm{*conn};

    const auto ip = peerIp(req);

    // Rate-limit first — never even let an attacker know whether the
    // username exists if they've hit the failure threshold.
    if (ip.has_value() && !limiter.allow(*ip)) {
        auditor.loginFailed("(rate-limited)", ip, std::string{"rate_limit"});
        cb(makeJsonError(drogon::k429TooManyRequests, "too many attempts"));
        return;
    }

    // Body parse + minimal shape check. We do NOT echo the offending
    // values into the response — keeps validation feedback consistent
    // whether the issue was a missing key or a wrong-type value.
    auto body = parseJsonBody(req);
    if (!body.has_value()) {
        cb(makeJsonError(drogon::k400BadRequest, "invalid json body"));
        return;
    }
    if (!(*body).isMember("username") || !(*body)["username"].isString() ||
        !(*body).isMember("password") || !(*body)["password"].isString()) {
        cb(makeJsonError(drogon::k400BadRequest,
                         "username and password are required strings"));
        return;
    }
    const std::string username = (*body)["username"].asString();
    const std::string password = (*body)["password"].asString();

    auto user = acc::db::findUserByUsername(*conn, username);

    // Constant-ish-time response: we run the bcrypt verify even on an
    // unknown user (using a sentinel hash). This avoids leaking whether
    // a username exists via timing. The sentinel is a real bcrypt hash
    // of a random string so verifyPassword does the full ~250 ms of work.
    static const std::string kSentinelHash =
        "$2b$12$abcdefghijklmnopqrstuuFvL9hd4hKbgZsuPMfDDgVtFRf7sJgr3W";
    const std::string& effectiveHash = user.has_value()
                                            ? user->passwordHash
                                            : kSentinelHash;
    const bool passOk = verifyPassword(password, effectiveHash);

    if (!user.has_value() || !passOk) {
        limiter.recordAttempt(ip.value_or(std::string{}), /*success=*/false);
        auditor.loginFailed(username, ip);
        cb(makeJsonError(drogon::k401Unauthorized, "invalid credentials"));
        return;
    }

    // TOTP gate: required iff the user has a secret on record. Any
    // enrolled user MUST present a valid code on every login regardless
    // of role — we don't carve viewers out, because a viewer who took
    // the trouble to enrol clearly wants the extra factor.
    //
    // Failure mode: we return 401 with `{"error":"totp_required"}` for
    // BOTH "missing code" and "wrong code". Distinguishing the two would
    // tell an attacker that password + username were valid (they passed
    // the bcrypt check) which is precisely the info MFA exists to deny.
    const bool requires2fa =
        user->totpSecret.has_value() && !user->totpSecret->empty();
    if (requires2fa) {
        const bool bodyHasTotp =
            (*body).isMember("totp") && (*body)["totp"].isString();
        bool totpOk = false;
        if (bodyHasTotp) {
            const std::string code = (*body)["totp"].asString();
            totpOk = totp::verifyCode(*user->totpSecret, code);
        }
        if (!totpOk) {
            // Count the failed TOTP attempt against the rate limiter and
            // emit an audit row. Note we DO NOT call recordAttempt(true)
            // for a password-correct-but-TOTP-wrong login — from the
            // limiter's POV this is still a failed authentication.
            limiter.recordAttempt(ip.value_or(std::string{}), /*success=*/false);
            auditor.loginFailed(username, ip,
                                std::string{"totp_required"});
            // Status 401; body matches the password-failure case in
            // information content — same JSON shape (`error` key).
            Json::Value out;
            out["error"] = "totp_required";
            auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
            resp->setStatusCode(drogon::k401Unauthorized);
            cb(resp);
            return;
        }
    }

    // Success path: mint session + cookie.
    acc::db::Session sess;
    try {
        sess = sm.create(user->id, userAgent(req), ip,
                         ctx.deps->sessionTtl);
    } catch (const std::exception& ex) {
        LOG_WARN << "login: session create failed: " << ex.what();
        cb(makeJsonError(drogon::k500InternalServerError,
                         "could not create session"));
        return;
    }

    // Update last_login best-effort — failure here doesn't deny login.
    try {
        (void)acc::db::updateUserLastLogin(*conn, user->id, sess.createdAt);
    } catch (...) {
        // Swallow — last_login is a UX-quality field, not a security gate.
    }

    limiter.recordAttempt(ip.value_or(std::string{}), /*success=*/true);
    auditor.loginSuccess(user->id, ip);

    Json::Value out;
    out["user"] = userToJson(*user);

    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    resp->addCookie(makeSessionCookie(
        sess.id,
        static_cast<int>(ctx.deps->sessionTtl.count()),
        ctx.deps->secureCookie));
    cb(resp);
}

// POST /api/logout
void handleLogout(const HandlerCtx&                                   ctx,
                  const drogon::HttpRequestPtr&                        req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    if (!conn) {
        // Filter should have attached one; defensive open-of-own as backup.
        conn = ctx.deps->connectionFactory();
        if (!conn) {
            cb(makeJsonError(drogon::k500InternalServerError, "db unavailable"));
            return;
        }
    }
    SessionManager sm{*conn};
    Auditor        auditor{*conn};

    const std::string& cookieVal =
        req->getCookie(std::string{kSessionCookieName});
    if (!cookieVal.empty()) {
        sm.revoke(cookieVal);
    }
    auto uid = userIdFromRequest(req);
    if (uid.has_value()) {
        auditor.logout(*uid, peerIp(req));
    }

    Json::Value out;
    out["status"] = "ok";
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    resp->addCookie(makeClearedSessionCookie(ctx.deps->secureCookie));
    cb(resp);
}

// GET /api/me
void handleMe(const HandlerCtx&                                   /*ctx*/,
              const drogon::HttpRequestPtr&                        req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    auto uid  = userIdFromRequest(req);
    if (!conn || !uid.has_value()) {
        cb(makeJsonError(drogon::k500InternalServerError,
                         "auth context missing"));
        return;
    }
    auto user = acc::db::findUserById(*conn, *uid);
    if (!user.has_value()) {
        cb(makeJsonError(drogon::k404NotFound, "user not found"));
        return;
    }
    auto resp = drogon::HttpResponse::newHttpJsonResponse(userToJson(*user));
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

// GET /api/users  (admin only)
void handleListUsers(const HandlerCtx&                                   /*ctx*/,
                     const drogon::HttpRequestPtr&                        req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    if (!conn) {
        cb(makeJsonError(drogon::k500InternalServerError, "db unavailable"));
        return;
    }
    // We don't have a "list all users" repo helper today. The user table
    // is small (admin-managed); a direct prepared query keeps us free of
    // a repo change.
    constexpr std::string_view kSqlListAll =
        "SELECT id, username, password_hash, role, totp_secret, created_at, "
        "       last_login "
        "FROM users ORDER BY id ASC;";

    Json::Value arr{Json::arrayValue};
    auto s = conn->prepare(kSqlListAll);
    while (s.step()) {
        acc::db::User u;
        u.id           = s.columnInt(0);
        u.username     = s.columnText(1);
        u.passwordHash = s.columnText(2);
        u.role         = acc::db::roleFromString(s.columnText(3));
        u.totpSecret   = s.columnOptText(4);
        u.createdAt    = s.columnInt(5);
        u.lastLogin    = s.columnOptInt(6);
        arr.append(userToJson(u));
    }
    Json::Value out;
    out["users"] = arr;
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

// POST /api/users  (admin only)
void handleCreateUser(const HandlerCtx&                                   /*ctx*/,
                      const drogon::HttpRequestPtr&                        req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    if (!conn) {
        cb(makeJsonError(drogon::k500InternalServerError, "db unavailable"));
        return;
    }
    auto body = parseJsonBody(req);
    if (!body.has_value()) {
        cb(makeJsonError(drogon::k400BadRequest, "invalid json body"));
        return;
    }
    if (!(*body).isMember("username") || !(*body)["username"].isString() ||
        !(*body).isMember("password") || !(*body)["password"].isString() ||
        !(*body).isMember("role")     || !(*body)["role"].isString()) {
        cb(makeJsonError(drogon::k400BadRequest,
                         "username, password, role required"));
        return;
    }
    const std::string username = (*body)["username"].asString();
    const std::string password = (*body)["password"].asString();
    const std::string roleStr  = (*body)["role"].asString();

    if (!isValidUsername(username)) {
        cb(makeJsonError(drogon::k400BadRequest,
                         "invalid username (3-64 chars, [A-Za-z0-9._-])"));
        return;
    }
    if (!isValidPassword(password)) {
        cb(makeJsonError(drogon::k400BadRequest,
                         "password too short (min 12 chars)"));
        return;
    }
    acc::db::Role role;
    try {
        role = acc::db::roleFromString(roleStr);
    } catch (...) {
        cb(makeJsonError(drogon::k400BadRequest,
                         "role must be admin, mod, or viewer"));
        return;
    }

    acc::db::User u{};
    u.username     = username;
    try {
        u.passwordHash = hashPassword(password);
    } catch (const std::exception& ex) {
        LOG_WARN << "create-user: bcrypt failed: " << ex.what();
        cb(makeJsonError(drogon::k500InternalServerError, "hash failed"));
        return;
    }
    u.role         = role;
    u.totpSecret   = std::nullopt;
    u.createdAt    = realtimeClock()();
    u.lastLogin    = std::nullopt;

    int64_t newId = 0;
    try {
        newId = acc::db::insertUser(*conn, u);
    } catch (const acc::db::SqliteError& ex) {
        // 19 == SQLITE_CONSTRAINT (UNIQUE on username).
        if (ex.code() == 19) {
            cb(makeJsonError(drogon::k409Conflict, "username already exists"));
            return;
        }
        LOG_WARN << "create-user: insert failed: " << ex.what();
        cb(makeJsonError(drogon::k500InternalServerError, "insert failed"));
        return;
    }
    u.id = newId;

    auto actor = userIdFromRequest(req);
    Auditor auditor{*conn};
    if (actor.has_value()) {
        Json::Value details;
        details["username"] = username;
        details["role"]     = roleStr;
        auditor.userAction(*actor, newId, "create", peerIp(req),
                           std::move(details));
    }

    auto resp = drogon::HttpResponse::newHttpJsonResponse(userToJson(u));
    resp->setStatusCode(drogon::k201Created);
    cb(resp);
}

// DELETE /api/users/{id}  (admin only; can't delete self)
void handleDeleteUser(const HandlerCtx&                                   /*ctx*/,
                      const drogon::HttpRequestPtr&                        req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    if (!conn) {
        cb(makeJsonError(drogon::k500InternalServerError, "db unavailable"));
        return;
    }
    auto targetId = extractUserIdFromPath(req->path());
    if (!targetId.has_value()) {
        cb(makeJsonError(drogon::k400BadRequest, "invalid user id in path"));
        return;
    }
    auto actor = userIdFromRequest(req);
    if (actor.has_value() && *actor == *targetId) {
        cb(makeJsonError(drogon::k400BadRequest, "cannot delete self"));
        return;
    }
    if (!acc::db::findUserById(*conn, *targetId).has_value()) {
        cb(makeJsonError(drogon::k404NotFound, "user not found"));
        return;
    }
    const bool ok = acc::db::deleteUser(*conn, *targetId);
    if (!ok) {
        cb(makeJsonError(drogon::k404NotFound, "user not found"));
        return;
    }
    if (actor.has_value()) {
        Auditor auditor{*conn};
        auditor.userAction(*actor, *targetId, "delete", peerIp(req));
    }
    Json::Value out;
    out["status"] = "ok";
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

// POST /api/users/{id}/password  (admin OR self)
void handleChangePassword(const HandlerCtx&                                   /*ctx*/,
                          const drogon::HttpRequestPtr&                        req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    if (!conn) {
        cb(makeJsonError(drogon::k500InternalServerError, "db unavailable"));
        return;
    }
    auto targetId = extractUserIdFromPath(req->path());
    if (!targetId.has_value()) {
        cb(makeJsonError(drogon::k400BadRequest, "invalid user id in path"));
        return;
    }
    auto actor = userIdFromRequest(req);
    auto role  = roleFromRequest(req);
    if (!actor.has_value() || !role.has_value()) {
        cb(makeJsonError(drogon::k500InternalServerError,
                         "auth context missing"));
        return;
    }
    const bool isAdmin = (*role == acc::db::Role::Admin);
    const bool isSelf  = (*actor == *targetId);
    if (!isAdmin && !isSelf) {
        cb(makeJsonError(drogon::k403Forbidden, "forbidden"));
        return;
    }

    auto body = parseJsonBody(req);
    if (!body.has_value() ||
        !(*body).isMember("password") || !(*body)["password"].isString()) {
        cb(makeJsonError(drogon::k400BadRequest, "password required"));
        return;
    }
    const std::string newPass = (*body)["password"].asString();
    if (!isValidPassword(newPass)) {
        cb(makeJsonError(drogon::k400BadRequest,
                         "password too short (min 12 chars)"));
        return;
    }

    // Hash, then write via raw SQL (no dedicated repo helper today).
    std::string newHash;
    try {
        newHash = hashPassword(newPass);
    } catch (const std::exception& ex) {
        LOG_WARN << "change-password: bcrypt failed: " << ex.what();
        cb(makeJsonError(drogon::k500InternalServerError, "hash failed"));
        return;
    }
    constexpr std::string_view kSqlUpdate =
        "UPDATE users SET password_hash = ?1 WHERE id = ?2;";
    auto s = conn->prepare(kSqlUpdate);
    s.bindText(1, newHash);
    s.bindInt (2, *targetId);
    s.step();

    // Revoke all sessions for the target — any leaked cookie becomes useless.
    SessionManager sm{*conn};
    (void)sm.revokeAllForUser(*targetId);

    Auditor auditor{*conn};
    auditor.userAction(*actor, *targetId, "update_password", peerIp(req));

    Json::Value out;
    out["status"] = "ok";
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

// POST /api/users/{id}/role  (admin only; can't change own role)
void handleChangeRole(const HandlerCtx&                                   /*ctx*/,
                      const drogon::HttpRequestPtr&                        req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    if (!conn) {
        cb(makeJsonError(drogon::k500InternalServerError, "db unavailable"));
        return;
    }
    auto targetId = extractUserIdFromPath(req->path());
    if (!targetId.has_value()) {
        cb(makeJsonError(drogon::k400BadRequest, "invalid user id in path"));
        return;
    }
    auto actor = userIdFromRequest(req);
    if (actor.has_value() && *actor == *targetId) {
        cb(makeJsonError(drogon::k400BadRequest, "cannot change own role"));
        return;
    }

    auto body = parseJsonBody(req);
    if (!body.has_value() ||
        !(*body).isMember("role") || !(*body)["role"].isString()) {
        cb(makeJsonError(drogon::k400BadRequest, "role required"));
        return;
    }
    const std::string roleStr = (*body)["role"].asString();
    acc::db::Role     newRole;
    try {
        newRole = acc::db::roleFromString(roleStr);
    } catch (...) {
        cb(makeJsonError(drogon::k400BadRequest,
                         "role must be admin, mod, or viewer"));
        return;
    }
    if (!acc::db::findUserById(*conn, *targetId).has_value()) {
        cb(makeJsonError(drogon::k404NotFound, "user not found"));
        return;
    }

    constexpr std::string_view kSqlUpdate =
        "UPDATE users SET role = ?1 WHERE id = ?2;";
    auto s = conn->prepare(kSqlUpdate);
    s.bindText(1, acc::db::roleToString(newRole));
    s.bindInt (2, *targetId);
    s.step();

    // Force re-login: a session minted under the old role would otherwise
    // still pass the role check until natural expiry.
    SessionManager sm{*conn};
    (void)sm.revokeAllForUser(*targetId);

    if (actor.has_value()) {
        Auditor auditor{*conn};
        Json::Value details;
        details["new_role"] = roleStr;
        auditor.userAction(*actor, *targetId, "update_role", peerIp(req),
                           std::move(details));
    }
    Json::Value out;
    out["status"] = "ok";
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

// ---------------------------------------------------------------------------
// TOTP enrolment lifecycle: enroll -> confirm -> (eventually) disable.
//
// Why three endpoints rather than one "set secret" call?
//   Because the server has to generate the secret (the client cannot be
//   trusted to pick high-entropy bytes), but we must NOT persist that
//   secret to the DB before the client has demonstrated they can produce
//   valid codes from it — otherwise a network glitch between enroll and
//   confirm leaves the user locked out with a working secret on disk that
//   no one has the QR for. The pending-store + confirm dance covers the
//   round-trip with a 10-minute safety window.
//
// Auth model: all three endpoints require an authenticated session. None
// of them require admin/mod role — every user manages their own MFA.
// ---------------------------------------------------------------------------

// POST /api/me/totp/enroll
void handleTotpEnroll(const HandlerCtx&                                   /*ctx*/,
                      const drogon::HttpRequestPtr&                        req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    auto uid  = userIdFromRequest(req);
    if (!conn || !uid.has_value()) {
        cb(makeJsonError(drogon::k500InternalServerError,
                         "auth context missing"));
        return;
    }
    auto user = acc::db::findUserById(*conn, *uid);
    if (!user.has_value()) {
        cb(makeJsonError(drogon::k404NotFound, "user not found"));
        return;
    }
    // Already-enrolled users must explicitly disable before re-enrolling
    // — protects against an accidental re-enrol clobbering a working
    // secret. 409 (Conflict) communicates "your current state forbids
    // this action" more precisely than 400 (which means "bad request").
    if (user->totpSecret.has_value() && !user->totpSecret->empty()) {
        Json::Value out;
        out["error"] = "already_enrolled";
        auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
        resp->setStatusCode(drogon::k409Conflict);
        cb(resp);
        return;
    }

    std::string secret;
    try {
        secret = totp::generateSecret();
    } catch (const std::exception& ex) {
        // Generation failure means either RAND_bytes failed (PRNG broken)
        // or liboath init failed. Both are infrastructure problems, not
        // user-facing — surface as 500 and let the operator investigate.
        // We intentionally don't echo `ex.what()` into the JSON response;
        // the message could contain liboath error-code text we'd rather
        // see only in our own logs.
        LOG_WARN << "totp/enroll: generateSecret failed: " << ex.what();
        cb(makeJsonError(drogon::k500InternalServerError,
                         "totp enrolment unavailable"));
        return;
    }

    const int64_t now = realtimeClock()();
    putPending(*uid, secret, now);

    Json::Value out;
    out["secret"]          = secret;
    out["provisioningUri"] = totp::provisioningUri(secret, user->username);
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

// POST /api/me/totp/confirm  — body: {"code":"123456"}
void handleTotpConfirm(const HandlerCtx&                                   /*ctx*/,
                       const drogon::HttpRequestPtr&                        req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    auto uid  = userIdFromRequest(req);
    if (!conn || !uid.has_value()) {
        cb(makeJsonError(drogon::k500InternalServerError,
                         "auth context missing"));
        return;
    }

    auto body = parseJsonBody(req);
    if (!body.has_value() ||
        !(*body).isMember("code") || !(*body)["code"].isString()) {
        cb(makeJsonError(drogon::k400BadRequest, "code required"));
        return;
    }
    const std::string code = (*body)["code"].asString();

    const int64_t now = realtimeClock()();
    auto pending = takePending(*uid, now);
    if (!pending.has_value()) {
        // No active enrolment OR it expired. 400 ("bad request") fits
        // better than 404 because the resource isn't a thing the user
        // can introspect — it's an in-flight protocol state.
        cb(makeJsonError(drogon::k400BadRequest, "no pending enrolment"));
        return;
    }

    if (!totp::verifyCode(*pending, code)) {
        // Pending entry stays intact (takePending doesn't remove it on
        // happy path either — only on expiry). Caller can retry without
        // re-enrolling. 400 + plain message; we do NOT echo the code
        // back in the error body (would log into proxies).
        cb(makeJsonError(drogon::k400BadRequest, "invalid code"));
        return;
    }

    // Verified — persist to DB and drop the pending entry.
    constexpr std::string_view kSqlUpdate =
        "UPDATE users SET totp_secret = ?1 WHERE id = ?2;";
    auto s = conn->prepare(kSqlUpdate);
    s.bindText(1, *pending);
    s.bindInt (2, *uid);
    s.step();

    clearPending(*uid);

    Auditor auditor{*conn};
    auditor.userAction(*uid, *uid, "totp.enrolled", peerIp(req));

    Json::Value out;
    out["status"]       = "ok";
    out["totpEnabled"]  = true;
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

// POST /api/me/totp/disable  — body: {"code":"123456"}
//
// We require a valid current TOTP code to disable. Forbids "stolen
// session cookie + click 'disable MFA'" attacks: the attacker has the
// browser session but not the authenticator app, so they can't disarm
// the second factor without it.
void handleTotpDisable(const HandlerCtx&                                   /*ctx*/,
                       const drogon::HttpRequestPtr&                        req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb)
{
    auto conn = connectionFromRequest(req);
    auto uid  = userIdFromRequest(req);
    if (!conn || !uid.has_value()) {
        cb(makeJsonError(drogon::k500InternalServerError,
                         "auth context missing"));
        return;
    }
    auto user = acc::db::findUserById(*conn, *uid);
    if (!user.has_value()) {
        cb(makeJsonError(drogon::k404NotFound, "user not found"));
        return;
    }
    if (!user->totpSecret.has_value() || user->totpSecret->empty()) {
        // Nothing to disable. 400 communicates the state mismatch without
        // leaking whether someone else has TOTP set — the caller IS the
        // user in question, so no information leak risk here.
        cb(makeJsonError(drogon::k400BadRequest, "totp not enrolled"));
        return;
    }

    auto body = parseJsonBody(req);
    if (!body.has_value() ||
        !(*body).isMember("code") || !(*body)["code"].isString()) {
        cb(makeJsonError(drogon::k400BadRequest, "code required"));
        return;
    }
    const std::string code = (*body)["code"].asString();
    if (!totp::verifyCode(*user->totpSecret, code)) {
        cb(makeJsonError(drogon::k401Unauthorized, "invalid code"));
        return;
    }

    constexpr std::string_view kSqlUpdate =
        "UPDATE users SET totp_secret = NULL WHERE id = ?1;";
    auto s = conn->prepare(kSqlUpdate);
    s.bindInt(1, *uid);
    s.step();

    // Also drop any pending enrolment so the next /enroll call starts
    // fresh — leaving a stale pending entry around would be a footgun.
    clearPending(*uid);

    Auditor auditor{*conn};
    auditor.userAction(*uid, *uid, "totp.disabled", peerIp(req));

    Json::Value out;
    out["status"]      = "ok";
    out["totpEnabled"] = false;
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(drogon::k200OK);
    cb(resp);
}

}  // namespace

void registerAuthRoutes(drogon::HttpAppFramework& app, EndpointDeps deps)
{
    // Validate prod-safety invariants at boot: a non-Secure cookie running
    // against anything other than a loopback dev box is a footgun. We
    // *log loudly* rather than refuse: tests pass secureCookie=false and
    // we don't want them to crash the whole framework.
    if (!deps.secureCookie) {
        LOG_WARN << "auth: secureCookie=false — only use this in dev/test "
                    "(plaintext session cookies will be sent over HTTP).";
    }

    // Wire dependencies for the filters (factories) so they can create
    // connections on demand.
    setAuthDependencies(
        // SessionManagerFactory — unused right now (filter constructs its
        // own SessionManager from the per-request Connection) but kept
        // wired so future code that wants a managed SM doesn't have to
        // re-plumb it.
        [factory = deps.connectionFactory]() {
            auto conn = factory();
            return std::make_shared<SessionManager>(*conn);
        },
        deps.connectionFactory);

    auto ctx = std::make_shared<HandlerCtx>();
    ctx->deps = std::make_shared<EndpointDeps>(std::move(deps));

    // Public endpoints (no auth filter).
    app.registerHandler(
        "/api/login",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleLogin(*ctx, req, std::move(cb));
        },
        {drogon::Post});

    // Authenticated endpoints — RequireAuth wraps these.
    app.registerHandler(
        "/api/logout",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleLogout(*ctx, req, std::move(cb));
        },
        {drogon::Post, "acc::auth::RequireAuth"});

    app.registerHandler(
        "/api/me",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleMe(*ctx, req, std::move(cb));
        },
        {drogon::Get, "acc::auth::RequireAuth"});

    // TOTP enrolment lifecycle — all require an authenticated session,
    // none require admin/mod role. Order matters for readability only;
    // Drogon registers them independently.
    app.registerHandler(
        "/api/me/totp/enroll",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleTotpEnroll(*ctx, req, std::move(cb));
        },
        {drogon::Post, "acc::auth::RequireAuth"});

    app.registerHandler(
        "/api/me/totp/confirm",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleTotpConfirm(*ctx, req, std::move(cb));
        },
        {drogon::Post, "acc::auth::RequireAuth"});

    app.registerHandler(
        "/api/me/totp/disable",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleTotpDisable(*ctx, req, std::move(cb));
        },
        {drogon::Post, "acc::auth::RequireAuth"});

    // Admin endpoints — RequireAdmin enforces role.
    app.registerHandler(
        "/api/users",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            // Method dispatch is done by Drogon via the constraint list.
            if (req->method() == drogon::Get) {
                handleListUsers(*ctx, req, std::move(cb));
            } else {
                handleCreateUser(*ctx, req, std::move(cb));
            }
        },
        {drogon::Get, drogon::Post, "acc::auth::RequireAdmin"});

    // The /api/users/{id}/... family — we use registerHandlerViaRegex so
    // a single registration covers all three sub-routes; the handler
    // dispatches on method + path-suffix to the right backing function.
    // Justification: keeps the route table compact and the URL-parsing
    // logic in one place (extractUserIdFromPath).
    app.registerHandlerViaRegex(
        R"(^/api/users/\d+$)",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            // The only method we route here is DELETE.
            handleDeleteUser(*ctx, req, std::move(cb));
        },
        {drogon::Delete, "acc::auth::RequireAdmin"});

    // Password change — admin or self. The handler itself enforces the
    // self-or-admin rule because RequireAuth alone can't express "or self".
    app.registerHandlerViaRegex(
        R"(^/api/users/\d+/password$)",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleChangePassword(*ctx, req, std::move(cb));
        },
        {drogon::Post, "acc::auth::RequireAuth"});

    app.registerHandlerViaRegex(
        R"(^/api/users/\d+/role$)",
        [ctx](const drogon::HttpRequestPtr&                       req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            handleChangeRole(*ctx, req, std::move(cb));
        },
        {drogon::Post, "acc::auth::RequireAdmin"});
}

}  // namespace acc::auth
