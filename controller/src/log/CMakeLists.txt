# SPDX-License-Identifier: MIT
#
# ACC log parser — OBJECT library that's linked into controller_core. We use
# OBJECT (not STATIC) so the compiled TUs are visible to both the main binary
# and the test executable without duplicating symbols at link time.

add_library(controller_log OBJECT
    events.hpp
    parser.hpp
    parser.cpp
)

# Public headers are accessed as "log/parser.hpp" (i.e. relative to src/) — the
# parent already exports src/ from controller_core, but we re-publish here so
# the OBJECT lib is consumable on its own (e.g. for fuzz harnesses).
target_include_directories(controller_log PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(controller_log
    PUBLIC
        Drogon::Drogon         # for jsoncpp's <json/value.h>
    PRIVATE
        controller_warnings
)
