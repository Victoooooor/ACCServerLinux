# SPDX-License-Identifier: MIT
#
# Tests for controller_instance. Mirrors the pattern of tests/CMakeLists.txt
# (single binary, GoogleTest, gtest_discover_tests for ctest integration).

add_executable(controller_instance_tests
    config_test.cpp
)

target_link_libraries(controller_instance_tests
    PRIVATE
        controller_instance
        controller_warnings
)
if(TARGET GTest::gtest_main)
    target_link_libraries(controller_instance_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_instance_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_instance_tests)
