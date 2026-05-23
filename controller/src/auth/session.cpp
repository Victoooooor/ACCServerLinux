// SPDX-License-Identifier: Apache-2.0

#include "auth/session.hpp"

#include "db/connection.hpp"

#include <openssl/rand.h>

#include <array>
#include <chrono>
#include <stdexcept>
#include <string>

namespace acc::auth {

namespace {

// Hex-encode an arbitrary byte sequence to lowercase ASCII. Avoids dragging
// in an extra dep just to format 32 bytes; hand-rolled is trivial here.
std::string hexEncode(const std::array<unsigned char, 32>& bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(bytes.size() * 2);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[(i * 2) + 0] = kHex[(bytes[i] >> 4) & 0x0F];
        out[(i * 2) + 1] = kHex[ bytes[i]       & 0x0F];
    }
    return out;
}

}  // namespace

std::string generateSessionId()
{
    std::array<unsigned char, 32> buf{};  // 32 bytes = 256 bits
    // RAND_bytes returns 1 on success; 0 means the PRNG is broken or
    // unseeded. On Linux the kernel CSPRNG is always seeded so a 0 here
    // really is exceptional — we surface as an exception so the calling
    // login handler returns 500 rather than silently issuing a weak token.
    if (RAND_bytes(buf.data(), static_cast<int>(buf.size())) != 1) {
        throw std::runtime_error(
            "acc::auth::generateSessionId: RAND_bytes failed "
            "(OpenSSL PRNG unseeded — check /dev/urandom)");
    }
    return hexEncode(buf);
}

ClockFn realtimeClock()
{
    return []() -> int64_t {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return std::chrono::duration_cast<std::chrono::seconds>(now).count();
    };
}

SessionManager::SessionManager(acc::db::Connection& conn, ClockFn clock)
    : conn_{conn}, clock_{std::move(clock)}
{
}

acc::db::Session SessionManager::create(int64_t                    userId,
                                        std::optional<std::string> userAgent,
                                        std::optional<std::string> ip,
                                        std::chrono::seconds       ttl)
{
    acc::db::Session s{};
    s.id        = generateSessionId();
    s.userId    = userId;
    s.createdAt = clock_();
    s.expiresAt = s.createdAt + static_cast<int64_t>(ttl.count());
    s.userAgent = std::move(userAgent);
    s.ip        = std::move(ip);

    // Insert via the repo. UNIQUE-violation on the id column is theoretically
    // possible (1 in 2^256) but operationally never — if it ever fires the
    // repo will throw SqliteError which bubbles up to the handler as 500.
    acc::db::insertSession(conn_, s);
    return s;
}

std::optional<acc::db::User> SessionManager::validate(std::string_view sessionId)
{
    if (sessionId.empty()) {
        // Cookie absent or empty — short-circuit before touching the DB so
        // anonymous traffic isn't measurably more expensive.
        return std::nullopt;
    }
    auto sess = acc::db::findSessionById(conn_, sessionId);
    if (!sess.has_value()) {
        return std::nullopt;
    }
    if (sess->expiresAt <= clock_()) {
        // Lazy expiry: row may still be in the DB until the sweep runs but
        // we treat it as gone from the application's POV. We deliberately
        // do NOT delete here — a high-traffic GET shouldn't write — that's
        // sweepExpired()'s job on a timer.
        return std::nullopt;
    }
    auto user = acc::db::findUserById(conn_, sess->userId);
    if (!user.has_value()) {
        // User was deleted while session was live. The CASCADE on the
        // foreign key would normally drop the session row too, so this
        // branch covers only races (delete completes between findSession
        // and findUser); still possible, so we handle it explicitly.
        return std::nullopt;
    }
    return user;
}

void SessionManager::revoke(std::string_view sessionId)
{
    if (sessionId.empty()) return;
    // Ignore the bool return — callers don't distinguish "already gone"
    // from "just removed"; in both cases the desired post-condition holds.
    (void)acc::db::deleteSessionById(conn_, sessionId);
}

int SessionManager::revokeAllForUser(int64_t userId)
{
    return acc::db::deleteSessionsByUser(conn_, userId);
}

int SessionManager::sweepExpired()
{
    return acc::db::deleteExpiredSessions(conn_, clock_());
}

}  // namespace acc::auth
