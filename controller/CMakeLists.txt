cmake_minimum_required(VERSION 3.20)
project(acc_controller
    VERSION 0.0.1
    DESCRIPTION "ACC dedicated-server controller (Drogon)"
    LANGUAGES CXX)

# ---------- Standards ----------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile_commands.json for clangd/IDE tooling.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

# ---------- ccache (optional) ----------
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    message(STATUS "ccache found: ${CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
endif()

# ---------- Options ----------
option(CONTROLLER_BUILD_TESTS "Build controller test suite" ON)
option(CONTROLLER_FORCE_FETCH_DROGON
       "Always use FetchContent for Drogon even if a system install exists" OFF)

# ---------- Warnings ----------
add_library(controller_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(controller_warnings INTERFACE
        -Wall -Wextra -Wpedantic
        -Wshadow -Wnon-virtual-dtor
        -Wcast-align -Wunused
        -Woverloaded-virtual -Wconversion -Wsign-conversion
        -Wnull-dereference -Wdouble-promotion -Wformat=2)
endif()

# ---------- Drogon ----------
# Prefer system package; otherwise fall back to FetchContent.
set(_drogon_found FALSE)
if(NOT CONTROLLER_FORCE_FETCH_DROGON)
    find_package(Drogon CONFIG QUIET)
    if(Drogon_FOUND)
        message(STATUS "Drogon found via find_package (${Drogon_VERSION})")
        set(_drogon_found TRUE)
    endif()
endif()

if(NOT _drogon_found)
    message(STATUS "Drogon not found — fetching v1.9.13 via FetchContent")
    include(FetchContent)
    set(BUILD_CTL OFF CACHE BOOL "" FORCE)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_DROGON_SHARED OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(BUILD_DOC OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        drogon
        GIT_REPOSITORY https://github.com/drogonframework/drogon.git
        GIT_TAG        v1.9.13
        GIT_SHALLOW    TRUE
        GIT_SUBMODULES_RECURSE TRUE
        SYSTEM        # suppress Drogon's own header warnings in our TUs
    )
    FetchContent_MakeAvailable(drogon)
endif()

# Drogon's public headers trip our strict warnings (-Wconversion etc.).
# Mark the target's include dirs as SYSTEM so downstream TUs ignore those.
if(TARGET drogon)
    get_target_property(_drogon_inc drogon INTERFACE_INCLUDE_DIRECTORIES)
    if(_drogon_inc)
        set_target_properties(drogon PROPERTIES
            INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_drogon_inc}")
    endif()
endif()

# Drogon transitively pulls in jsoncpp + sqlite3 + OpenSSL + zlib via its
# own find_package() calls. We re-find here so we can link them explicitly
# and so the build fails early with a clear message if any are missing.
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(SQLite3 REQUIRED)

# CMake < 3.25's FindSQLite3 doesn't export the SQLite3::SQLite3 target.
# Debian 12 ships cmake 3.25 but its module is patched inconsistently;
# create the alias defensively so subdirs can link the modern name.
if(SQLite3_FOUND AND NOT TARGET SQLite3::SQLite3)
    add_library(SQLite3::SQLite3 INTERFACE IMPORTED)
    set_target_properties(SQLite3::SQLite3 PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${SQLite3_INCLUDE_DIRS}"
        INTERFACE_LINK_LIBRARIES      "${SQLite3_LIBRARIES}")
endif()

# jsoncpp ships either as a CMake config package or via pkg-config.
find_package(jsoncpp CONFIG QUIET)
if(NOT jsoncpp_FOUND)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(JSONCPP REQUIRED IMPORTED_TARGET jsoncpp)
endif()

# liboath (oath-toolkit) — REQUIRED for TOTP. Declared at root so the
# imported target PkgConfig::OATH is visible to every subdir, including
# tests/auth/ which links against it directly to generate deterministic
# codes for round-trip tests.
find_package(PkgConfig REQUIRED)
pkg_check_modules(OATH REQUIRED IMPORTED_TARGET liboath)
message(STATUS "liboath found via pkg-config (${OATH_VERSION})")

# ---------- Feature OBJECT libraries ----------
# Each feature lives in its own subdir as an OBJECT library and is composed
# into controller_core below. Add new feature subdirs the same way.
add_subdirectory(src/log)
add_subdirectory(src/instance)
add_subdirectory(src/docker)
add_subdirectory(src/db)
add_subdirectory(src/auth)
add_subdirectory(src/lazytainer)
add_subdirectory(src/ws)
add_subdirectory(src/api/instances)
add_subdirectory(src/api/audit)

# ---------- Library: controller_core ----------
# Keep handlers/business logic in a library so tests can link against it
# without re-compiling main.cpp.
add_library(controller_core STATIC
    src/api/health.cpp
    src/config.cpp
    src/wiring/bootstrap.cpp
    src/wiring/spa_fallback.cpp
    src/wiring/reconciler.cpp
    src/wiring/netholder_recovery.cpp
)
target_include_directories(controller_core PUBLIC src)
target_link_libraries(controller_core
    PUBLIC
        Drogon::Drogon
        controller_log
        controller_instance
        controller_docker
        controller_db
        controller_auth
        controller_lazytainer
        controller_ws
        controller_api_instances
        controller_api_audit
    PRIVATE
        controller_warnings
)

# ---------- Executable ----------
add_executable(controller src/main.cpp)
target_link_libraries(controller
    PRIVATE
        controller_core
        controller_warnings
        Drogon::Drogon
        OpenSSL::SSL
        OpenSSL::Crypto
        ZLIB::ZLIB
        SQLite3::SQLite3
)
if(TARGET jsoncpp_lib)
    target_link_libraries(controller PRIVATE jsoncpp_lib)
elseif(TARGET PkgConfig::JSONCPP)
    target_link_libraries(controller PRIVATE PkgConfig::JSONCPP)
endif()

set_target_properties(controller PROPERTIES
    OUTPUT_NAME "controller"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

# ---------- Tests ----------
if(CONTROLLER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ---------- Install ----------
include(GNUInstallDirs)
install(TARGETS controller RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

message(STATUS "")
message(STATUS "==== ACC controller configuration ====")
message(STATUS "  Build type     : ${CMAKE_BUILD_TYPE}")
message(STATUS "  C++ standard   : ${CMAKE_CXX_STANDARD}")
message(STATUS "  Tests          : ${CONTROLLER_BUILD_TESTS}")
message(STATUS "  ccache         : ${CCACHE_PROGRAM}")
message(STATUS "======================================")
message(STATUS "")
