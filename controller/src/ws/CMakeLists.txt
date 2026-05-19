# SPDX-License-Identifier: MIT
#
# WebSocket subsystem — per-instance log streaming.
#
# OBJECT library matching the sibling modules (controller_log,
# controller_docker, controller_auth, controller_db). Composed into
# controller_core in the root CMakeLists.txt. The single LogsController is
# wired in via Drogon's DrObject reflection at app startup.

add_library(controller_ws OBJECT
    event_bus.hpp        event_bus.cpp
    bus_registry.hpp     bus_registry.cpp
    log_tailer.hpp       log_tailer.cpp
    logs_controller.hpp  logs_controller.cpp
)

# Public include = src/ so callers address headers as "ws/event_bus.hpp"
# (matching the existing "log/parser.hpp" / "db/connection.hpp" style).
target_include_directories(controller_ws PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(controller_ws
    PUBLIC
        Drogon::Drogon          # WebSocketController + jsoncpp + trantor logger
        controller_log          # LogEvent variant + Parser
        controller_docker       # acc::docker::Client (DockerLogStreamer adapter)
        controller_db           # InstancesRepo (instance existence check)
        controller_auth         # RequireAuth filter — referenced by constraint
    PRIVATE
        controller_warnings
)
