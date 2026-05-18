# SPDX-License-Identifier: MIT
#
# Docker Engine API client — OBJECT library linked into controller_core.
# Mirrors the structure of src/log and src/instance: OBJECT lib so the
# compiled TUs are visible to both the controller binary and the test
# executable without duplicating symbols at link time.

add_library(controller_docker OBJECT
    errors.hpp
    types.hpp
    client.hpp
    client.cpp
)

# Headers are addressed as `docker/client.hpp` from outside this dir.
target_include_directories(controller_docker PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(controller_docker
    PUBLIC
        Drogon::Drogon          # HttpClient + coroutine support + jsoncpp
    PRIVATE
        controller_warnings
)
