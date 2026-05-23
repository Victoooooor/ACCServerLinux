// SPDX-License-Identifier: Apache-2.0
//
// Tests for auth::totp::* — the RFC 6238 wrapper over liboath.
//
// Strategy:
//   * Where possible, drive verifyCode() with codes we compute ourselves
//     via liboath's generator path (we link liboath in this test target
//     directly so we have access to oath_totp_generate). That gives us
//     deterministic round-trips: hand verify a code, expect true; tweak
//     a digit, expect false; shift `now` past the window, expect false.
//   * For provisioningUri(), we assert the URI shape and a handful of
//     percent-encoding requirements rather than the full string match —
//     the latter would be brittle to comment/order changes.
//   * generateSecret() is checked for the documented invariants
//     (length, base32 alphabet, uniqueness across calls).

#include "auth/totp.hpp"

#include <liboath/oath.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_set>

using acc::auth::OathError;
using acc::auth::totp::generateSecret;
using acc::auth::totp::provisioningUri;
using acc::auth::totp::verifyCode;

namespace {

// All-uppercase RFC 4648 base32 alphabet (no padding chars — we accept
// unpadded base32). Used to spot-check generateSecret output.
constexpr std::string_view kBase32Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

// "Hello!" 6 bytes -> base32 "JBSWY3DPEHPK3PXP" is a famous test vector
// in many TOTP docs. We use a 20-byte (160-bit) secret instead since
// that's what RFC 4226 actually mandates — short secrets are explicitly
// rejected by our verifyCode (see totp.cpp's "shorter would still
// validate in liboath but represents a misuse" comment).
//
// 20-byte known-secret: 0x00..0x13 sequential, base32-encodes to:
//   "AAAQEAYEAUDAOCAJBIFQYDIOB4"... we just compute the encoding at
// runtime via liboath so the test stays canonical even if we ever
// change the input bytes.
const std::string& knownGoodSecret()
{
    static const std::string secret = []() {
        // Force oath_init via a no-op call — generateSecret() guarantees
        // init on first invocation, but the test fixture might call into
        // raw oath_base32_encode before generateSecret() ever runs.
        (void)oath_init();
        // 20 raw bytes, sequential. The exact pattern doesn't matter for
        // any test below — the round-trip is what we exercise.
        unsigned char raw[20];
        for (int i = 0; i < 20; ++i) raw[i] = static_cast<unsigned char>(i);
        char*  enc    = nullptr;
        size_t encLen = 0;
        const int rc  = oath_base32_encode(
            reinterpret_cast<const char*>(raw), sizeof(raw), &enc, &encLen);
        EXPECT_EQ(rc, OATH_OK);
        std::string out{enc, encLen};
        ::free(enc);
        return out;
    }();
    return secret;
}

// Compute a TOTP code for `secret` at `whenUnix` via liboath. Used to
// pre-compute the "right answer" so verifyCode round-trips deterministically.
std::string makeCodeAt(const std::string& base32Secret, int64_t whenUnix)
{
    (void)oath_init();
    // Decode base32 -> raw.
    char*  raw    = nullptr;
    size_t rawLen = 0;
    EXPECT_EQ(
        oath_base32_decode(base32Secret.data(), base32Secret.size(),
                           &raw, &rawLen),
        OATH_OK);

    char codeBuf[7] = {};
    const int rc = oath_totp_generate(
        raw, rawLen,
        static_cast<time_t>(whenUnix),
        /*time_step_size=*/30,
        /*start_offset=*/0,
        /*digits=*/6,
        codeBuf);
    EXPECT_EQ(rc, OATH_OK);

    // Best-effort wipe before free.
    std::memset(raw, 0, rawLen);
    ::free(raw);

    return std::string{codeBuf};
}

std::chrono::system_clock::time_point fromUnix(int64_t epochSec)
{
    return std::chrono::system_clock::time_point{
        std::chrono::seconds{epochSec}};
}

}  // namespace

TEST(TotpTest, GenerateSecret_Is32CharsBase32)
{
    const std::string s = generateSecret();
    EXPECT_EQ(s.size(), 32u) << "20 bytes -> 32 base32 chars (no padding)";
    // All chars must be in the base32 alphabet.
    for (char c : s) {
        EXPECT_NE(kBase32Alphabet.find(c), std::string_view::npos)
            << "non-base32 char in secret: '" << c << "'";
    }
}

TEST(TotpTest, GenerateSecret_IsUniqueAcrossCalls)
{
    // Collisions across 10 fresh 160-bit secrets are astronomically
    // unlikely (~2^-150 birthday). If this ever flakes, RAND_bytes is
    // broken — and that's a worse problem than a flaky test.
    std::unordered_set<std::string> seen;
    for (int i = 0; i < 10; ++i) {
        const auto [it, inserted] = seen.insert(generateSecret());
        (void)it;
        EXPECT_TRUE(inserted) << "duplicate secret on iteration " << i;
    }
}

TEST(TotpTest, VerifyCode_RoundTripsCurrentWindow)
{
    const auto& secret = knownGoodSecret();
    const int64_t now  = 1'700'000'000;   // arbitrary; well past 1970
    const auto code    = makeCodeAt(secret, now);

    EXPECT_TRUE(verifyCode(secret, code, fromUnix(now), /*window=*/1));
}

TEST(TotpTest, VerifyCode_AcceptsPreviousAndNextWindowWithinDefault)
{
    const auto& secret = knownGoodSecret();
    const int64_t now  = 1'700'000'000;
    const int64_t prev = now - 30;  // one step back
    const int64_t next = now + 30;  // one step forward

    const auto codePrev = makeCodeAt(secret, prev);
    const auto codeNext = makeCodeAt(secret, next);

    // Verifying with `now` as the wall clock and window=1 should accept
    // both prev and next codes.
    EXPECT_TRUE(verifyCode(secret, codePrev, fromUnix(now), /*window=*/1));
    EXPECT_TRUE(verifyCode(secret, codeNext, fromUnix(now), /*window=*/1));
}

TEST(TotpTest, VerifyCode_RejectsBeyondWindow)
{
    const auto& secret = knownGoodSecret();
    const int64_t now    = 1'700'000'000;
    const int64_t farPast   = now - (30 * 5);  // 5 steps back
    const int64_t farFuture = now + (30 * 5);  // 5 steps forward

    const auto codeFarPast   = makeCodeAt(secret, farPast);
    const auto codeFarFuture = makeCodeAt(secret, farFuture);

    EXPECT_FALSE(verifyCode(secret, codeFarPast,   fromUnix(now), /*window=*/1));
    EXPECT_FALSE(verifyCode(secret, codeFarFuture, fromUnix(now), /*window=*/1));
    // window=0 -> ONLY the exact current step matches.
    const auto codeExact = makeCodeAt(secret, now);
    EXPECT_TRUE(verifyCode(secret, codeExact, fromUnix(now), /*window=*/0));
    // A code from one step ago should fail with window=0.
    EXPECT_FALSE(
        verifyCode(secret, makeCodeAt(secret, now - 30),
                   fromUnix(now), /*window=*/0));
}

TEST(TotpTest, VerifyCode_RejectsMalformedCode)
{
    const auto& secret = knownGoodSecret();
    const int64_t now  = 1'700'000'000;
    const auto when    = fromUnix(now);

    // Length wrong.
    EXPECT_FALSE(verifyCode(secret, "12345",   when));
    EXPECT_FALSE(verifyCode(secret, "1234567", when));
    EXPECT_FALSE(verifyCode(secret, "",        when));
    // Non-digit chars.
    EXPECT_FALSE(verifyCode(secret, "12345a",  when));
    EXPECT_FALSE(verifyCode(secret, "abcdef",  when));
    EXPECT_FALSE(verifyCode(secret, "   1  ",  when));
    // Right shape, wrong code (overwhelmingly unlikely to coincidentally
    // match — and if it ever does on some calendar boundary, we get a
    // flake we'll investigate not a silent pass).
    EXPECT_FALSE(verifyCode(secret, "000000",  when, /*window=*/0));
}

TEST(TotpTest, VerifyCode_RejectsMalformedSecret)
{
    const int64_t now = 1'700'000'000;
    const auto when   = fromUnix(now);

    // Empty.
    EXPECT_FALSE(verifyCode("", "123456", when));
    // Contains non-base32 chars.
    EXPECT_FALSE(verifyCode("!!!notbase32!!!", "123456", when));
    // Valid base32 alphabet but too short (decodes to < 16 bytes).
    // Single "A" -> decode is ambiguous; "AAAA" -> ~2 raw bytes.
    EXPECT_FALSE(verifyCode("AAAA", "123456", when));
}

TEST(TotpTest, VerifyCode_AcceptsWhitespaceAndLowercaseInSecret)
{
    // RFC 4648 base32 is case-insensitive; many authenticator apps format
    // the secret with spaces. Our normaliser should handle both.
    const auto& secret = knownGoodSecret();
    const int64_t now  = 1'700'000'000;
    const auto code    = makeCodeAt(secret, now);

    // Lowercase variant.
    std::string lower = secret;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    EXPECT_TRUE(verifyCode(lower, code, fromUnix(now)));

    // Spaced variant ("ABCD EFGH IJKL ...").
    std::string spaced;
    for (size_t i = 0; i < secret.size(); ++i) {
        spaced.push_back(secret[i]);
        if (i % 4 == 3 && i + 1 < secret.size()) spaced.push_back(' ');
    }
    EXPECT_TRUE(verifyCode(spaced, code, fromUnix(now)));
}

TEST(TotpTest, VerifyCode_NegativeWindowTreatedAsZero)
{
    // A negative window value would be a caller bug; we clamp to 0
    // rather than reject (cheap and removes a footgun for the endpoint
    // wiring).
    const auto& secret = knownGoodSecret();
    const int64_t now  = 1'700'000'000;
    const auto code    = makeCodeAt(secret, now);
    EXPECT_TRUE(verifyCode(secret, code, fromUnix(now), /*window=*/-5));
    EXPECT_FALSE(
        verifyCode(secret, makeCodeAt(secret, now - 30),
                   fromUnix(now), /*window=*/-5));
}

TEST(TotpTest, ProvisioningUri_HasExpectedShape)
{
    const std::string secret = "JBSWY3DPEHPK3PXP";
    const std::string uri = provisioningUri(secret, "alice");

    // Prefix.
    EXPECT_EQ(uri.find("otpauth://totp/"), 0u);
    // Default issuer in label + query.
    EXPECT_NE(uri.find("ACCServerLinux%3Aalice"), std::string::npos)
        << "uri=" << uri;
    EXPECT_NE(uri.find("secret=JBSWY3DPEHPK3PXP"), std::string::npos);
    EXPECT_NE(uri.find("issuer=ACCServerLinux"), std::string::npos);
    EXPECT_NE(uri.find("algorithm=SHA1"), std::string::npos);
    EXPECT_NE(uri.find("digits=6"), std::string::npos);
    EXPECT_NE(uri.find("period=30"), std::string::npos);
}

TEST(TotpTest, ProvisioningUri_PercentEncodesUnsafeChars)
{
    // Username with characters that need encoding: '@', '/', ' '.
    const std::string uri =
        provisioningUri("JBSWY3DPEHPK3PXP", "a@b/c d", "Iss/Issuer");
    EXPECT_EQ(uri.find("otpauth://totp/"), 0u);
    // '@' -> %40, '/' -> %2F, ' ' -> %20
    EXPECT_NE(uri.find("a%40b%2Fc%20d"), std::string::npos) << "uri=" << uri;
    // Issuer's '/' encoded too.
    EXPECT_NE(uri.find("Iss%2FIssuer"), std::string::npos);
}

TEST(TotpTest, ProvisioningUri_CustomIssuer)
{
    const std::string uri =
        provisioningUri("JBSWY3DPEHPK3PXP", "u", "MyCorp");
    EXPECT_NE(uri.find("MyCorp%3Au"), std::string::npos) << "uri=" << uri;
    EXPECT_NE(uri.find("issuer=MyCorp"), std::string::npos);
}
