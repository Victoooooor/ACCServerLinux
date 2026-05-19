# SPDX-License-Identifier: MIT
#
# /api/instances REST endpoints.
#
# OBJECT library, same shape as every other feature dir under src/. Composed
# into controller_core in the root CMakeLists.txt (link line `controller_api_instances`).
#
# Headers are addressed as `api/instances/handlers.hpp` from outside this
# directory — matches the existing `auth/endpoints.hpp` / `db/connection.hpp`
# style. The PUBLIC include rises two levels (`../..`) to land on src/, the
# same trick every sibling feature dir uses.

add_library(controller_api_instances OBJECT
    dto.hpp        dto.cpp
    service.hpp    service.cpp
    handlers.hpp   handlers.cpp
)

target_include_directories(controller_api_instances PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../..
)

target_link_libraries(controller_api_instances
    PUBLIC
        Drogon::Drogon              # filters, request/response, jsoncpp, coroutines
        controller_docker           # docker::Client + ContainerCreateSpec
        controller_db               # InstancesRepo + Connection
        controller_instance         # InstanceConfig + config_io + config_json
        controller_lazytainer       # SidecarManager + SidecarConfig
        controller_auth             # RequireAuth/Mod/Admin filters + Auditor
    PRIVATE
        OpenSSL::Crypto             # RAND_bytes for instance UUID generation
        controller_warnings
)
