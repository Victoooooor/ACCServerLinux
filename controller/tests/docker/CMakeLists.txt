# SPDX-License-Identifier: MIT
#
# GTest binary for the Docker Engine API client. Mirrors tests/log and
# tests/instance: a single binary registered with gtest_discover_tests so
# ctest picks up every TEST() automatically.

add_executable(controller_docker_tests
    client_test.cpp
)

target_link_libraries(controller_docker_tests
    PRIVATE
        controller_docker
        Drogon::Drogon
        controller_warnings
)

# Same conditional as the sibling test subdirs: gtest_main is reached
# either through the system-installed GTest::gtest_main alias or the
# FetchContent-built `gtest_main` target.
if(TARGET GTest::gtest_main)
    target_link_libraries(controller_docker_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_docker_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_docker_tests)
