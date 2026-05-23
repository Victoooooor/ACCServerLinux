// SPDX-License-Identifier: Apache-2.0
//
// Tests for auth::hashPassword / auth::verifyPassword.
//
// We avoid asserting concrete hash bytes — bcrypt is randomised by design.
// Instead we verify the contract:
//   * round-trip: verify(plaintext, hash(plaintext)) -> true
//   * wrong password rejected (single bit flip, prefix, suffix, empty)
//   * hash format has the bcrypt `$2b$<cost>$` prefix at the expected cost
//   * two hashes of the same plaintext differ (salt is fresh per call)
//   * verify rejects empty / malformed hashes without throwing
//   * cost below minimum is rejected loudly

#include "auth/password.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <string_view>

using acc::auth::hashPassword;
using acc::auth::verifyPassword;

namespace {
// A 12-cost hash takes ~250 ms; keep the test count modest. Use a
// shorter cost (10) for the bulk of test cases — the security-critical
// property (round-trip + uniqueness) doesn't depend on the cost being
// production-grade.
constexpr int kTestCost = 10;
}  // namespace

TEST(PasswordTest, RoundTripVerifiesSamePlaintext)
{
    const std::string h = hashPassword("correct horse battery staple",
                                       kTestCost);
    EXPECT_TRUE(verifyPassword("correct horse battery staple", h));
}

TEST(PasswordTest, WrongPasswordRejected)
{
    const std::string h = hashPassword("correct horse battery staple",
                                       kTestCost);
    EXPECT_FALSE(verifyPassword("correct horse battery stapl",  h));  // 1 char short
    EXPECT_FALSE(verifyPassword("Correct horse battery staple", h));  // case flip
    EXPECT_FALSE(verifyPassword("correct horse battery staple ", h)); // trailing space
    EXPECT_FALSE(verifyPassword("",                              h));
    EXPECT_FALSE(verifyPassword("totally different",             h));
}

TEST(PasswordTest, HashStartsWithBcryptPrefixAndCorrectCost)
{
    const std::string h = hashPassword("hunter2hunter2", /*cost=*/11);
    // bcrypt setting prefix: $2b$<cost-zero-padded>$
    ASSERT_GE(h.size(), 7u);
    EXPECT_EQ(h.substr(0, 4), "$2b$");
    EXPECT_EQ(h.substr(4, 3), "11$");
}

TEST(PasswordTest, DefaultCostIs12)
{
    const std::string h = hashPassword("x_some_password_here");
    ASSERT_GE(h.size(), 7u);
    EXPECT_EQ(h.substr(0, 7), "$2b$12$");
}

TEST(PasswordTest, TwoHashesOfSameInputDiffer_FreshSaltEachCall)
{
    const std::string h1 = hashPassword("repeat-me-plz", kTestCost);
    const std::string h2 = hashPassword("repeat-me-plz", kTestCost);
    EXPECT_NE(h1, h2);
    // But both still verify against the same plaintext.
    EXPECT_TRUE(verifyPassword("repeat-me-plz", h1));
    EXPECT_TRUE(verifyPassword("repeat-me-plz", h2));
}

TEST(PasswordTest, VerifyRejectsEmptyAndMalformedHashesWithoutThrowing)
{
    // Empty hash — caller passed bad data; never throws.
    EXPECT_FALSE(verifyPassword("anything", ""));
    // Garbage that doesn't parse as a bcrypt setting.
    EXPECT_FALSE(verifyPassword("anything", "not-a-bcrypt-hash"));
    // Plausible-looking but truncated.
    EXPECT_FALSE(verifyPassword("anything", "$2b$"));
    // Wrong-algo prefix ($1$ is md5-crypt). crypt_r() will accept the
    // setting but it'll fail to round-trip against a bcrypt-shaped input
    // -- guarantees verify returns false rather than throwing.
    EXPECT_FALSE(verifyPassword("anything", "$1$abcd$0123456789ab"));
}

TEST(PasswordTest, CostBelowMinimumThrows)
{
    EXPECT_THROW((void)hashPassword("anything", 9), std::runtime_error);
    EXPECT_THROW((void)hashPassword("anything", 0), std::runtime_error);
    EXPECT_THROW((void)hashPassword("anything", -1), std::runtime_error);
}

TEST(PasswordTest, VerifyToleratesEmptyPlaintext)
{
    const std::string h = hashPassword("password-not-empty", kTestCost);
    // Empty plaintext is a perfectly legal libxcrypt input — it should
    // simply not match a non-empty plaintext's hash.
    EXPECT_FALSE(verifyPassword("", h));

    // And an empty plaintext hashes-and-round-trips on its own. Some apps
    // forbid empty passwords entirely (we do at the endpoint layer), but
    // the primitive itself must behave correctly.
    const std::string hEmpty = hashPassword("", kTestCost);
    EXPECT_TRUE(verifyPassword("", hEmpty));
    EXPECT_FALSE(verifyPassword("nonempty", hEmpty));
}
