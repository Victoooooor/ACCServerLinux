// SPDX-License-Identifier: Apache-2.0

#include "auth/totp.hpp"

#include <liboath/oath.h>
#include <openssl/rand.h>

#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>

namespace acc::auth::totp {

namespace {

// liboath requires a one-time `oath_init()`. The matching `oath_done()`
// would be called at process shutdown — but the controller is a long-
// lived daemon, and the leaked-state cost on exit is zero (the OS reclaims
// every page). We therefore do NOT register an atexit hook: the dtor-order
// nightmare of having atexit-handlers fire after Drogon's event loop has
// torn down is worse than the harmless leak.
std::once_flag g_oathInitFlag;
int            g_oathInitRc{0};

void ensureOathInit()
{
    std::call_once(g_oathInitFlag, []() {
        g_oathInitRc = ::oath_init();
    });
    if (g_oathInitRc != OATH_OK) {
        throw OathError(
            "acc::auth::totp: oath_init failed",
            g_oathInitRc);
    }
}

// 160-bit (20-byte) raw secret per RFC 4226 §4 / RFC 6238 §5.1.
constexpr std::size_t kSecretRawBytes = 20;

// liboath's TOTP base32 helpers expect a SECRET buffer of at least 20
// raw bytes. base32(20 bytes) == 32 ASCII chars (no padding). We size
// the encode/decode scratch with a comfortable margin to absorb any
// padding bytes a future liboath revision might write.
constexpr std::size_t kBase32BufBytes = 64;

// All TOTP codes generated/validated by this module are RFC 6238 default
// shape: 6 digits, 30-second step, SHA-1. We don't expose configurability
// because every authenticator app we care about uses these defaults, and
// supporting other shapes (8 digits, 60s step, SHA-256) would multiply the
// surface for very little real-world payoff.
constexpr unsigned kTotpDigits     = 6;
constexpr unsigned kTotpStepSecs   = 30;

// Percent-encode the characters in `s` that are unsafe inside a URL
// component (anything outside the unreserved set per RFC 3986 §2.3).
// otpauth://issuer:user can contain ':' — we encode it (%3A) for the
// label component, which is conservative but correct per the Google
// Authenticator KeyUriFormat spec.
std::string percentEncode(std::string_view s)
{
    static const char kHex[] = "0123456789ABCDEF";
    auto isUnreserved = [](unsigned char c) -> bool {
        return (c >= 'A' && c <= 'Z')
            || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9')
            || c == '-' || c == '_' || c == '.' || c == '~';
    };
    std::string out;
    out.reserve(s.size());
    for (char raw : s) {
        const auto c = static_cast<unsigned char>(raw);
        if (isUnreserved(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// Strip ASCII whitespace and ASCII case-normalise (base32 is canonically
// uppercase). Many authenticator apps echo the secret back in lowercase or
// with friendly spaces ("ABCD EFGH IJKL ..."); we accept both shapes.
std::string normaliseBase32(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc == ' ' || uc == '\t' || uc == '\r' || uc == '\n' || uc == '-') {
            continue;
        }
        if (uc >= 'a' && uc <= 'z') {
            out.push_back(static_cast<char>(uc - ('a' - 'A')));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Decode a base32-encoded TOTP secret into raw bytes via liboath. Returns
// the actual decoded length via outLen. On any decode failure (illegal
// character, truncated input) returns -1 and leaves outLen untouched —
// the caller treats that as "bad secret" without throwing.
//
// We do NOT throw on decode failure because the secret might have come
// from an attacker-controlled enrolment confirm payload, and we don't want
// to give them a way to convert "wrong characters" into observable
// exception-based timing/log signal.
int decodeBase32Secret(std::string_view base32In,
                       std::array<char, kBase32BufBytes>& outBuf,
                       std::size_t& outLen)
{
    const std::string normalised = normaliseBase32(base32In);
    if (normalised.empty()) {
        return -1;
    }

    // liboath signature: oath_base32_decode(in, inlen, out, outlen).
    // - in  : char* input
    // - out : char** receives a fresh malloc'd buffer (we free it) OR
    //         char*  if we pre-allocate (depends on liboath version).
    // We use the *malloc-returns* variant because every liboath version
    // exposes it the same way; copy into our stack buffer immediately.
    char*  rawOut    = nullptr;
    size_t rawOutLen = 0;
    const int rc = ::oath_base32_decode(
        normalised.data(),
        normalised.size(),
        &rawOut,
        &rawOutLen);
    if (rc != OATH_OK || rawOut == nullptr) {
        if (rawOut != nullptr) ::free(rawOut);
        return -1;
    }
    if (rawOutLen == 0 || rawOutLen > outBuf.size()) {
        ::free(rawOut);
        return -1;
    }
    std::memcpy(outBuf.data(), rawOut, rawOutLen);
    // Best-effort wipe of the heap buffer before freeing — liboath doesn't
    // do this itself and the secret material is sensitive.
    std::memset(rawOut, 0, rawOutLen);
    ::free(rawOut);
    outLen = rawOutLen;
    return 0;
}

}  // namespace

std::string generateSecret()
{
    ensureOathInit();

    std::array<unsigned char, kSecretRawBytes> raw{};
    if (::RAND_bytes(raw.data(), static_cast<int>(raw.size())) != 1) {
        throw std::runtime_error(
            "acc::auth::totp::generateSecret: RAND_bytes failed "
            "(OpenSSL PRNG unseeded — check /dev/urandom)");
    }

    // oath_base32_encode(input, inputLen, &output, &outputLen). output is
    // malloc'd by liboath; outputLen returns the encoded length (without a
    // trailing NUL, but the buffer IS NUL-terminated per the header docs).
    char*  encoded    = nullptr;
    size_t encodedLen = 0;
    const int rc = ::oath_base32_encode(
        reinterpret_cast<const char*>(raw.data()),
        raw.size(),
        &encoded,
        &encodedLen);
    if (rc != OATH_OK || encoded == nullptr) {
        if (encoded != nullptr) ::free(encoded);
        // Best-effort wipe of the raw secret before propagating the
        // exception — we don't want it lingering on the stack longer
        // than necessary if the exception unwinds many frames.
        std::memset(raw.data(), 0, raw.size());
        throw OathError(
            "acc::auth::totp::generateSecret: oath_base32_encode failed",
            rc);
    }
    std::string out{encoded, encodedLen};
    std::memset(encoded, 0, encodedLen);
    ::free(encoded);
    std::memset(raw.data(), 0, raw.size());
    return out;
}

bool verifyCode(std::string_view                       base32Secret,
                std::string_view                       code,
                std::chrono::system_clock::time_point  now,
                int                                    window)
{
    ensureOathInit();

    if (base32Secret.empty() || code.empty()) return false;
    if (window < 0) window = 0;

    // Defensive shape-check on the code: must be exactly 6 ASCII digits.
    // Skipping this lets liboath's validator do the same work — but doing
    // it ourselves keeps the error surface narrow (we never invoke the
    // liboath validator with garbage that might exercise odd code paths).
    if (code.size() != kTotpDigits) return false;
    for (char c : code) {
        if (c < '0' || c > '9') return false;
    }

    std::array<char, kBase32BufBytes> rawSecret{};
    std::size_t rawSecretLen = 0;
    if (decodeBase32Secret(base32Secret, rawSecret, rawSecretLen) != 0) {
        return false;
    }
    // RFC 4226 §4: HMAC-SHA1 keys MUST be at least 128 bits (16 bytes).
    // A shorter secret would still validate in liboath (the HMAC is keyed
    // with whatever you give it) but represents a misuse on the caller's
    // side; reject so a corrupted DB row doesn't silently accept weak codes.
    if (rawSecretLen < 16) {
        std::memset(rawSecret.data(), 0, rawSecret.size());
        return false;
    }

    // Convert chrono time_point -> unix epoch seconds (time_t). liboath
    // takes time_t and an *offset* (start_offset); we pass 0 offset and
    // let `now` itself carry the absolute time.
    const auto epochSec = std::chrono::duration_cast<std::chrono::seconds>(
                              now.time_since_epoch()).count();
    const time_t whenT = static_cast<time_t>(epochSec);

    // Materialise the code into a NUL-terminated buffer — liboath's
    // validator wants a C string for the candidate OTP.
    char codeBuf[kTotpDigits + 1];
    std::memcpy(codeBuf, code.data(), kTotpDigits);
    codeBuf[kTotpDigits] = '\0';

    // `otp_pos` is set by liboath to which window slot matched (negative
    // == past, positive == future, 0 == current). We ignore the value;
    // its only function in our API is "did anything match".
    int otpPos = 0;
    const int rc = ::oath_totp_validate(
        rawSecret.data(),
        rawSecretLen,
        whenT,
        kTotpStepSecs,
        /*start_offset=*/ 0,
        /*window=*/ static_cast<size_t>(window),
        codeBuf);
    (void)otpPos;

    // Wipe the raw secret as soon as we're done — minimises window during
    // which the plaintext key sits on the stack. The compiler may elide
    // memset on auto storage that's about to go out of scope, but for
    // a stack array this small the overhead of a guaranteed wipe is nil.
    std::memset(rawSecret.data(), 0, rawSecret.size());

    // oath_totp_validate returns:
    //   * >= 0  : matched at window-offset `rc` (so 0 = exact, ±N = drift)
    //   * OATH_INVALID_OTP (== -7): no match within window — NOT an error
    //   * other negative codes: real failure (bad input shape, etc.)
    //
    // We map "no match" and any "bad input" to false; we do NOT throw on
    // OATH_INVALID_OTP because that's just "wrong code" and the calling
    // login handler treats it as the normal 401 path.
    return rc >= 0;
}

std::string provisioningUri(std::string_view base32Secret,
                            std::string_view username,
                            std::string_view issuer)
{
    // The label component is conventionally "<issuer>:<user>". Both halves
    // get percent-encoded. The query string repeats `issuer` because some
    // older authenticator clients only honour the query value.
    std::string out;
    out.reserve(64 + base32Secret.size() + username.size() + issuer.size());
    out.append("otpauth://totp/");
    out.append(percentEncode(issuer));
    out.append("%3A");                          // ':' encoded
    out.append(percentEncode(username));
    out.append("?secret=");
    // The secret characters are all in the base32 alphabet (A-Z, 2-7),
    // all unreserved per RFC 3986. percent-encode is a no-op but cheap
    // and keeps the call symmetric with the label.
    out.append(percentEncode(base32Secret));
    out.append("&issuer=");
    out.append(percentEncode(issuer));
    out.append("&algorithm=SHA1&digits=6&period=30");
    return out;
}

}  // namespace acc::auth::totp
