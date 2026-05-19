# SPDX-License-Identifier: MIT
#
# /api/instances test binary. Mirrors the tests/auth + tests/db pattern:
#   * Single gtest executable, gtest_discover_tests so each TEST() shows
#     up in ctest -V as its own line.
#   * Source-tree macro lets the test resolve the migrations/ directory
#     no matter where ctest runs it from.
#
# We bundle dto_test + service_test + handlers_test into one binary. They
# share zero global state (each test fixture builds its own temp DB),
# and one binary saves link time vs three.

add_executable(controller_api_instances_tests
    dto_test.cpp
    service_test.cpp
    handlers_test.cpp
)

target_compile_definitions(controller_api_instances_tests PRIVATE
    ACC_CONTROLLER_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

target_link_libraries(controller_api_instances_tests
    PRIVATE
        controller_api_instances
        controller_auth
        controller_db
        controller_docker
        controller_instance
        controller_lazytainer
        Drogon::Drogon
        controller_warnings
)

if(TARGET GTest::gtest_main)
    target_link_libraries(controller_api_instances_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_api_instances_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_api_instances_tests)
