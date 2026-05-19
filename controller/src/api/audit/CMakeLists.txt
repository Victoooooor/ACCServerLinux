# SPDX-License-Identifier: MIT
#
# /api/audit REST endpoint.
#
# OBJECT library, same shape as every other feature dir under src/. Composed
# into controller_core in the root CMakeLists.txt (link line `controller_api_audit`).
#
# Headers are addressed as `api/audit/handlers.hpp` from outside this
# directory — matches the existing `api/instances/handlers.hpp` style. The
# PUBLIC include rises two levels (`../..`) to land on src/, the same trick
# every sibling feature dir uses.

add_library(controller_api_audit OBJECT
    dto.hpp
    handlers.hpp
    handlers.cpp
)

target_include_directories(controller_api_audit PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../..
)

target_link_libraries(controller_api_audit
    PUBLIC
        Drogon::Drogon              # filters, request/response, jsoncpp
        controller_db               # AuditRepo + UsersRepo + Connection
        controller_auth             # RequireAdmin filter + middleware helpers
    PRIVATE
        controller_warnings
)
