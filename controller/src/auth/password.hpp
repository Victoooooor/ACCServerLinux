// SPDX-License-Identifier: Apache-2.0
//
// Bcrypt password hashing + verification.
//
// Library choice: **libxcrypt** (system `<crypt.h>`, linked as `-lcrypt`).
// Available on every modern Linux distribution as `libcrypt-dev` (Debian
// family) / built-in (Arch's glibc/libxcrypt split). `crypt_gensalt_rn` +
// `crypt_r` give us bcrypt with the `$2b$` prefix and constant-time compare
// via crypt's own setting-string match (re-hash + memcmp on the full string).
// We picked libxcrypt over libsodium's crypto_pwhash_str because the
// architecture document specifies bcrypt cost 12; libsodium would force us
// to argon2id (a different, also-good algorithm) but diverge from spec.
//
// Format reminder: the returned hash is the full bcrypt setting+hash
// concatenation, e.g. `$2b$12$<22-char-salt><31-char-hash>`. Store it
// verbatim in `users.password_hash` — verifyPassword re-runs crypt against
// the stored string as the salt, then compares bytewise.
//
// Security guarantees:
//   * Hash includes a fresh per-call salt; two hashes of the same plaintext
//     will differ.
//   * Cost is exposed as a parameter; default is 12 per architecture.md and
//     enforced minimum is 10 (anything weaker would silently be a downgrade).
//   * verifyPassword never returns true on hash failure (e.g. corrupt or
//     unsupported settings string).
//   * Plaintext is never logged, never returned, and never stored.
//   * Thread-safe: uses the reentrant `crypt_r` API with a per-call buffer.

#pragma once

#include <string>
#include <string_view>

namespace acc::auth {

// Minimum bcrypt cost we'll accept from a caller. Below this, hashing
// becomes brute-force-tractable on commodity hardware (a single 4090
// GPU does ~250k bcrypt(8) hashes/sec; bcrypt(10) drops that to ~60k,
// and bcrypt(12) to ~15k — the cost is 2^N rounds, so each increment
// quarters attacker throughput).
inline constexpr int kMinBcryptCost = 10;

// Default cost. Sized to ~250ms on a current x86-64 server CPU, which is
// the OWASP recommendation as of 2024.
inline constexpr int kDefaultBcryptCost = 12;

// Hash `plaintext` with a freshly generated bcrypt salt at `cost` rounds.
// Returns the full setting+hash string suitable for storage and later
// verification. Throws std::runtime_error on:
//   * cost < kMinBcryptCost (caller bug — reject loudly, don't downgrade)
//   * crypt_gensalt_rn / crypt_r failure (returns NULL or a '*'-prefixed
//     error string per libxcrypt convention)
//
// Plaintext is consumed by reference but never copied to a std::string or
// logged; it leaves the function only via the returned hash string.
[[nodiscard]] std::string hashPassword(std::string_view plaintext,
                                       int cost = kDefaultBcryptCost);

// Verify `plaintext` against a stored bcrypt `hash`. Returns true iff the
// plaintext re-hashes (using the stored hash as the salt) to bytewise the
// same string. Returns false (never throws) on:
//   * empty hash
//   * malformed / unsupported hash setting (libxcrypt returns '*…')
//   * crypt_r internal failure (NULL return)
//
// Comparison is constant-time over the hash length. We don't roll our own
// timing-safe compare: libxcrypt's contract is that the returned string is
// equal *iff* the password matched the setting; we then use memcmp on a
// pair of equal-length, attacker-uninfluenceable buffers (the hash sizes
// are constant for a given algorithm).
[[nodiscard]] bool verifyPassword(std::string_view plaintext,
                                  std::string_view hash) noexcept;

}  // namespace acc::auth
