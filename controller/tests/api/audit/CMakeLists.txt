# SPDX-License-Identifier: MIT
#
# /api/audit test binary. Mirrors the tests/api/instances pattern:
#   * Single gtest executable, gtest_discover_tests so each TEST() shows
#     up in ctest -V as its own line.
#   * Source-tree macro lets the test resolve the migrations/ directory
#     no matter where ctest runs it from.
#
# The binary bundles repository-layer unit tests with the end-to-end
# Drogon test. They share zero global state across TESTs except the
# Drogon process singleton, which is started lazily by the E2E test and
# torn down via atexit (same pattern as the instances E2E test).

add_executable(controller_api_audit_tests
    handlers_test.cpp
)

target_compile_definitions(controller_api_audit_tests PRIVATE
    ACC_CONTROLLER_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

target_link_libraries(controller_api_audit_tests
    PRIVATE
        controller_api_audit
        controller_auth
        controller_db
        Drogon::Drogon
        controller_warnings
)

if(TARGET GTest::gtest_main)
    target_link_libraries(controller_api_audit_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_api_audit_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_api_audit_tests)
