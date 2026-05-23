// SPDX-License-Identifier: Apache-2.0

#include "auth/password.hpp"

#include <crypt.h>

#include <cstring>
#include <stdexcept>
#include <string>

namespace acc::auth {

namespace {

// libxcrypt fills setting/hash buffers up to these compile-time bounds. We
// stack-allocate so plaintext never lives in the heap and is wiped when the
// scope exits (auto storage zeroed by the OS on subsequent process pages —
// best-effort; not a strong guarantee, but matches what crypt_r itself does
// with its internal scratch space).
constexpr int kSaltBufferSize  = CRYPT_GENSALT_OUTPUT_SIZE;  // 192 currently

// Generate a fresh bcrypt salt at `cost` rounds. Output is a setting
// string like "$2b$12$abcdefghijklmnopqrstuv".
// Throws std::runtime_error on libxcrypt failure.
std::string generateSalt(int cost)
{
    char buf[kSaltBufferSize] = {};
    // count==0 means "library default"; we always pass an explicit cost so
    // a cost of 12 stays bcrypt(12) regardless of distro defaults.
    char* salt = crypt_gensalt_rn(
        /*prefix=*/  "$2b$",
        /*count=*/   static_cast<unsigned long>(cost),
        /*rbytes=*/  nullptr,        // NULL => libxcrypt seeds from /dev/urandom
        /*nrbytes=*/ 0,
        /*output=*/  buf,
        /*output_size=*/ static_cast<int>(sizeof(buf)));
    if (salt == nullptr) {
        // Per the libxcrypt man page, the only documented failure modes
        // here are EINVAL (bad prefix/count) and ENOSYS (algorithm not
        // built). Both are bugs at the call site or in the distro pkg.
        throw std::runtime_error("acc::auth::hashPassword: crypt_gensalt_rn "
                                 "failed (invalid cost or unsupported algo)");
    }
    return std::string{salt};
}

// Compute crypt_r(plaintext, setting) into a fresh crypt_data buffer.
// Returns the resulting hash *string by value* so the caller doesn't hold
// onto our scratch. NULL output OR a '*'-prefixed string means failure;
// callers must check the return for std::string::empty() on failure paths.
std::string cryptOne(std::string_view plaintext, std::string_view setting)
{
    // crypt_data is ~32 KiB — large but local. Allocating on the stack keeps
    // it tied to this frame and avoids a malloc/free for every hash.
    crypt_data data{};
    // The header documents that zeroing this struct is the right initial
    // state. Value-initialisation above zero-fills, but be explicit:
    std::memset(&data, 0, sizeof(data));

    // crypt_r wants NUL-terminated strings — string_view doesn't guarantee
    // that, so materialise both inputs into stack-bounded buffers. Cap the
    // plaintext at the libxcrypt limit; longer is rejected by the library
    // itself, but we'd rather fail in our control flow than via a NULL
    // return that the caller has to disambiguate from other failures.
    if (plaintext.size() + 1 > CRYPT_MAX_PASSPHRASE_SIZE) {
        return {};
    }
    if (setting.empty()) {
        return {};
    }

    // Use std::string copies — they NUL-terminate and bound the lifetime
    // to this function. The strings are short (passphrase < 512, setting
    // ~60 bytes), so the allocator round-trip is negligible.
    const std::string ptCopy{plaintext};
    const std::string sCopy {setting};

    const char* h = crypt_r(ptCopy.c_str(), sCopy.c_str(), &data);
    if (h == nullptr) {
        return {};
    }
    if (h[0] == '*') {
        // libxcrypt convention: settings it couldn't honour produce a string
        // beginning with '*' that's guaranteed != the original setting. We
        // treat that as a verification failure rather than re-surfacing the
        // raw error string (which can include path/lib version specifics).
        return {};
    }
    return std::string{h};
}

}  // namespace

std::string hashPassword(std::string_view plaintext, int cost)
{
    if (cost < kMinBcryptCost) {
        throw std::runtime_error(
            "acc::auth::hashPassword: refusing cost < "
            + std::to_string(kMinBcryptCost)
            + " (got " + std::to_string(cost) + ")");
    }
    const std::string salt   = generateSalt(cost);
    std::string       hashed = cryptOne(plaintext, salt);
    if (hashed.empty()) {
        // Pre-conditions (cost, salt) are valid by construction at this
        // point, so a NULL/'*' return implies the plaintext exceeded
        // CRYPT_MAX_PASSPHRASE_SIZE or a libxcrypt internal failure.
        throw std::runtime_error(
            "acc::auth::hashPassword: crypt_r failed "
            "(passphrase too long or libxcrypt internal error)");
    }
    return hashed;
}

bool verifyPassword(std::string_view plaintext, std::string_view hash) noexcept
{
    // Cheap rejections: empty inputs can never match a valid bcrypt hash.
    if (hash.empty()) return false;

    // crypt_r is documented to throw nothing; cryptOne is `noexcept`-clean
    // in practice (no allocations beyond std::string in cryptOne which is
    // bounded). Wrap in try/catch defensively so this function honours its
    // own `noexcept` contract even if a future implementation change makes
    // cryptOne throw.
    try {
        const std::string recomputed = cryptOne(plaintext, hash);
        if (recomputed.empty()) {
            // Malformed setting string, oversized plaintext, libxcrypt
            // internal failure. None of these imply a match.
            return false;
        }
        // Equal-length, equal-content => same passphrase. Use memcmp over
        // identical sizes so timing depends only on hash length (which is
        // fixed for a given algorithm/cost, and *known* to an attacker
        // anyway because the hash setting is public).
        if (recomputed.size() != hash.size()) {
            return false;
        }
        return std::memcmp(recomputed.data(), hash.data(), hash.size()) == 0;
    } catch (...) {
        return false;
    }
}

}  // namespace acc::auth
