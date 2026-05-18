# SPDX-License-Identifier: MIT
#
# GTest binary for the lazytainer sidecar lifecycle module. Mirrors the
# sibling tests/docker pattern: single binary registered with
# gtest_discover_tests so ctest picks up every TEST() automatically.

add_executable(controller_lazytainer_tests
    sidecar_test.cpp
)

target_link_libraries(controller_lazytainer_tests
    PRIVATE
        controller_lazytainer
        controller_docker
        Drogon::Drogon
        controller_warnings
)

if(TARGET GTest::gtest_main)
    target_link_libraries(controller_lazytainer_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_lazytainer_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_lazytainer_tests)
