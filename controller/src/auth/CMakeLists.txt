# SPDX-License-Identifier: MIT
#
# Authentication + authorization subsystem.
#
# OBJECT library, matching src/log / src/instance / src/docker / src/db —
# composed into controller_core in the root CMakeLists.txt.
#
# Dependencies:
#   * Drogon: cookies, HTTP filters, request/response, jsoncpp.
#   * OpenSSL::Crypto: RAND_bytes for session-id + TOTP-secret entropy.
#   * libxcrypt (`-lcrypt`): bcrypt via crypt_r / crypt_gensalt_rn.
#   * liboath (oath-toolkit): RFC 6238 TOTP via oath_totp_validate /
#                              oath_base32_{encode,decode}.
#
# libxcrypt is provided by the system on every modern Linux distro:
#   * Debian/Ubuntu: `apt install libcrypt-dev`
#   * Fedora/RHEL:   `dnf install libxcrypt-devel`
#   * Arch:          part of glibc/libxcrypt (already present)
# `find_package(libxcrypt)` is not standardised across CMake distributions,
# so we discover via pkg-config (works everywhere libxcrypt ships a .pc
# file, which is everywhere it ships). Fall back to plain `-lcrypt` if
# pkg-config isn't installed.
#
# liboath ships a .pc file (`liboath`) on every distro that packages
# oath-toolkit (`liboath-dev` on Debian/Ubuntu, `oath-toolkit` on Arch,
# `liboath-devel` on Fedora). We discover via pkg-config; if it's
# missing the configure step fails loudly so an operator sees the
# missing package immediately rather than at link time.

# Reuse PkgConfig if the root already required it (jsoncpp path); else load.
find_package(PkgConfig QUIET)

set(_crypt_link_target "")
if(PkgConfig_FOUND)
    # Both `libxcrypt` and `libcrypt` ship the same .pc on different distros
    # (Debian uses `libxcrypt`, Fedora uses `libcrypt`). Try both.
    pkg_check_modules(LIBXCRYPT IMPORTED_TARGET QUIET libxcrypt)
    if(NOT LIBXCRYPT_FOUND)
        pkg_check_modules(LIBXCRYPT IMPORTED_TARGET QUIET libcrypt)
    endif()
    if(LIBXCRYPT_FOUND)
        set(_crypt_link_target "PkgConfig::LIBXCRYPT")
        message(STATUS "auth: libxcrypt found via pkg-config "
                       "(${LIBXCRYPT_VERSION})")
    endif()
endif()

if(NOT _crypt_link_target)
    # Last-resort: assume the system has -lcrypt available (it does on
    # every glibc/libxcrypt host). The header is included via the standard
    # search path; the test build will catch a missing one immediately.
    set(_crypt_link_target "crypt")
    message(STATUS "auth: pkg-config did not find libxcrypt; "
                   "falling back to plain -lcrypt link")
endif()

# liboath: pkg_check_modules call lives in the root CMakeLists.txt so the
# imported target PkgConfig::OATH is visible in tests/auth/ as well. The
# TOTP code path is security-critical — root makes it REQUIRED with no
# silent degradation.

add_library(controller_auth OBJECT
    password.hpp     password.cpp
    session.hpp      session.cpp
    rate_limit.hpp   rate_limit.cpp
    audit.hpp        audit.cpp
    totp.hpp         totp.cpp
    middleware.hpp   middleware.cpp
    endpoints.hpp    endpoints.cpp
)

# Headers are addressed as `auth/password.hpp` from outside this dir,
# matching the existing `db/connection.hpp` / `log/parser.hpp` style.
target_include_directories(controller_auth PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(controller_auth
    PUBLIC
        Drogon::Drogon                # cookies, filters, request/response, jsoncpp
        controller_db                 # repos + Connection
        OpenSSL::Crypto               # RAND_bytes
        ${_crypt_link_target}         # libxcrypt for bcrypt
    PRIVATE
        controller_warnings
        PkgConfig::OATH               # liboath: TOTP + base32
)
