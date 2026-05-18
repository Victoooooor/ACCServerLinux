# SPDX-License-Identifier: MIT
#
# Auth subsystem tests. Mirrors tests/db/CMakeLists.txt:
#   * one ctest binary per top-level src/<feature> dir
#   * source-tree-rooted ACC_CONTROLLER_SOURCE_DIR so we can resolve the
#     `migrations/` directory regardless of CWD when ctest fires the test
#   * gtest_discover_tests so each TEST() becomes its own ctest entry
#
# We deliberately keep password_test / session_test / rate_limit_test /
# endpoints_test in one binary — they share no global state and the
# linker per-feature already amortises Drogon/sqlite cost; splitting four
# ways would multiply link time and disk traffic for no gain.

add_executable(controller_auth_tests
    password_test.cpp
    session_test.cpp
    rate_limit_test.cpp
    endpoints_test.cpp
)

target_compile_definitions(controller_auth_tests PRIVATE
    ACC_CONTROLLER_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

target_link_libraries(controller_auth_tests
    PRIVATE
        controller_auth
        controller_db
        Drogon::Drogon
        controller_warnings
)

if(TARGET GTest::gtest_main)
    target_link_libraries(controller_auth_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_auth_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_auth_tests)
