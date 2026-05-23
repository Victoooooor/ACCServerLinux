# SPDX-License-Identifier: MIT
#
# GTest binary covering db/: Connection, Migrator, and every repository.
# Mirrors tests/log/CMakeLists.txt: one executable, gtest_discover_tests,
# system-or-fetched gtest selection handled by the parent.

add_executable(controller_db_tests
    migrations_test.cpp
    users_repo_test.cpp
    instances_repo_test.cpp
    pool_test.cpp
)

# Expose controller/ as a compile-time macro so tests can locate the
# migrations/ directory regardless of CWD when ctest invokes them.
target_compile_definitions(controller_db_tests PRIVATE
    ACC_CONTROLLER_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

target_link_libraries(controller_db_tests
    PRIVATE
        controller_db
        Drogon::Drogon
        controller_warnings
)

if(TARGET GTest::gtest_main)
    target_link_libraries(controller_db_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_db_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_db_tests)
