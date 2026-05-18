# SPDX-License-Identifier: MIT
#
# ACC config struct + JSON (de)serialization + disk persistence.
#
# OBJECT library so it can be linked into both the controller binary and
# the test binary without re-compiling. PUBLIC include dir points at the
# enclosing src/ so headers are addressed as `instance/config.hpp`
# (matching the existing `api/health.hpp` style).

add_library(controller_instance OBJECT
    config.hpp
    config_json.hpp
    config.cpp
    config_io.hpp
    config_io.cpp
)

target_include_directories(controller_instance PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(controller_instance
    PUBLIC
        Drogon::Drogon          # for Json::Value (jsoncpp pulled by Drogon)
    PRIVATE
        controller_warnings
)
