// SPDX-License-Identifier: Apache-2.0
//
// RFC 6238 TOTP (Time-based One-Time Passwords) — wrapper around liboath
// (https://www.nongnu.org/oath-toolkit/). Used by the auth subsystem to add
// a second factor on top of bcrypt for any user that has enrolled.
//
// Why liboath instead of a pure-C++ HMAC-SHA1 implementation?
//   * liboath is the canonical RFC 4226 (HOTP) / 6238 (TOTP) reference
//     implementation, audited, packaged on every distro we care about
//     (Debian's `liboath-dev`, Arch's `oath-toolkit`), and the validation
//     entry point does constant-time comparison and resync-window handling
//     for us. Hand-rolling that here would just invite footguns (timing
//     leaks on the digest compare, off-by-one on the resync window).
//   * Cost: a tiny shared lib (<200 KiB), no extra runtime dependencies
//     beyond what oath-toolkit itself pulls (libgcrypt — already present).
//   * Build dep: discovered via pkg-config (`liboath`), see this dir's
//     CMakeLists.txt for the wiring.
//
// Security model + at-rest storage trade-off:
//   We store the base32-encoded TOTP secret *in plaintext* in the users
//   table (column `totp_secret`). Mirrors what Authy / Google Authenticator
//   server-side reference implementations do. Encrypting the secret with
//   an application-level key would push the secret material from "DB
//   compromise == game over" to "DB + key compromise == game over" — which
//   is a meaningful improvement only if the key lives outside the DB
//   backups (KMS, HSM). We don't ship a KMS today, so an encrypted column
//   would mostly add operational complexity without raising the real bar.
//   When/if we add a KMS, the encrypt path is a drop-in here (one helper
//   wrapping `storeSecret` / `loadSecret`).
//
// Threading + initialisation:
//   liboath requires a one-time `oath_init()` call before any other API
//   use; we guard with a std::once_flag inside the .cpp file. All public
//   functions in this header are thread-safe (liboath's internal state is
//   read-only after init).
//
// Public surface — three free functions in `acc::auth::totp`:
//   * generateSecret()      — fresh 160-bit base32-encoded secret
//   * verifyCode()          — RFC 6238 validate with configurable window
//   * provisioningUri()     — otpauth:// URI for QR-code enrolment

#pragma once

#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>

namespace acc::auth {

// Exception thrown by the TOTP wrapper when liboath returns a non-zero
// error code (init failure, base32 decode failure, etc.). The `.what()`
// payload is composed from the OATH operation that failed plus the
// numeric error code; we deliberately do NOT call `oath_strerror()` on
// the result string and embed it in logs by default, because some error
// strings would echo bytes from the (potentially attacker-controlled)
// input. Callers that want the textual reason can re-call the operation
// in a controlled context — verifyCode itself never throws on input it
// considers "wrong code", only on internal/init failures.
class OathError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;

    // Numeric liboath error code (oath_rc_*). Stored separately from the
    // message so a caller can branch on the kind without string parsing.
    [[nodiscard]] int code() const noexcept { return code_; }

    OathError(const std::string& what, int code)
        : std::runtime_error{what}, code_{code} {}

private:
    int code_{0};
};

namespace totp {

// Generate a fresh 160-bit (20-byte) random TOTP secret, base32-encoded.
// 160 bits is the RFC 4226 recommended size for HMAC-SHA1 HOTP/TOTP and
// what every commodity authenticator app expects. Base32 output is 32
// ASCII chars (no padding) — fits in a single line of QR-code metadata
// and a single grid of digits on a screen.
//
// Random bytes come from OpenSSL's RAND_bytes (the same source as
// session-id minting). Throws std::runtime_error if the kernel CSPRNG
// is unseeded (extraordinary on Linux), OathError if liboath's base32
// encoder fails (effectively impossible — it's a pure transform).
[[nodiscard]] std::string generateSecret();

// Verify a 6-digit code against a base32-encoded secret using the
// standard 30-second time step. `window` is the number of *additional*
// time steps to check on each side of `now`; with the default of 1 we
// accept a code generated in the previous 30s or next 30s window — that
// covers normal clock drift between client and server (also matches
// Google Authenticator's default behaviour).
//
// Returns false (does NOT throw) for:
//   * malformed code (length != 6, non-digits)
//   * malformed base32 secret
//   * code that doesn't match within the window
//   * empty secret or empty code
//
// Throws OathError only if liboath's *init* fails (one-time, at first
// call). After init, verifyCode is exception-free.
[[nodiscard]] bool verifyCode(
    std::string_view base32Secret,
    std::string_view code,
    std::chrono::system_clock::time_point now =
        std::chrono::system_clock::now(),
    int window = 1);

// Returns an `otpauth://` URI that the client can render as a QR code
// for enrolment. Format follows the de-facto Google Authenticator spec:
//   otpauth://totp/<issuer>:<username>?secret=<base32>&issuer=<issuer>&...
//
// Username + issuer are percent-encoded so any characters that would
// confuse a URL parser (':', '/', '?', '&', '#', space, non-ASCII) get
// escaped. The default algorithm/digits/period values (SHA1 / 6 / 30s)
// are what `verifyCode` enforces, so the QR contents are guaranteed to
// match what the server will accept.
//
// Does NOT validate that the secret is a well-formed base32 string —
// the caller is expected to have used `generateSecret()` or its own
// trusted input. (If you pass garbage in, the authenticator app will
// just produce garbage codes.)
[[nodiscard]] std::string provisioningUri(
    std::string_view base32Secret,
    std::string_view username,
    std::string_view issuer = "ACCServerLinux");

}  // namespace totp
}  // namespace acc::auth
