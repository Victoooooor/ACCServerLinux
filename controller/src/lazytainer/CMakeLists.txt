# SPDX-License-Identifier: MIT
#
# Lazytainer sidecar lifecycle — OBJECT library linked into controller_core.
# Mirrors the structure of src/docker and src/instance.

add_library(controller_lazytainer OBJECT
    config.hpp
    sidecar.hpp
    sidecar.cpp
)

# Headers are addressed as `lazytainer/sidecar.hpp` from outside this dir.
target_include_directories(controller_lazytainer PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(controller_lazytainer
    PUBLIC
        Drogon::Drogon          # drogon::Task + HttpClient (via docker::Client)
        controller_docker       # Client + ContainerCreateSpec + DockerError
    PRIVATE
        controller_warnings
)
