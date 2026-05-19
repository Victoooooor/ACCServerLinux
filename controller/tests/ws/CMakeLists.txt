# SPDX-License-Identifier: MIT
#
# WS subsystem tests. Mirrors tests/auth/CMakeLists.txt:
#   * one ctest binary per top-level src/<feature> dir
#   * source-tree-rooted ACC_CONTROLLER_SOURCE_DIR so we can resolve the
#     `migrations/` directory regardless of CWD when ctest fires the test
#   * gtest_discover_tests so each TEST() becomes its own ctest entry
#
# The four cpp files share zero global state so a single binary is
# correct; the logs_controller_test internally folds its assertions into
# one TEST() body because Drogon's HttpAppFramework is a process-wide
# singleton (see comment in that file's header).

add_executable(controller_ws_tests
    event_bus_test.cpp
    bus_registry_test.cpp
    log_tailer_test.cpp
    logs_controller_test.cpp
)

target_compile_definitions(controller_ws_tests PRIVATE
    ACC_CONTROLLER_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

target_link_libraries(controller_ws_tests
    PRIVATE
        controller_ws
        controller_log
        controller_db
        controller_auth
        controller_docker
        Drogon::Drogon
        controller_warnings
)

if(TARGET GTest::gtest_main)
    target_link_libraries(controller_ws_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_ws_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_ws_tests)
