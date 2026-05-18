# SPDX-License-Identifier: MIT
#
# GTest binary for the log parser. controller_log is an OBJECT lib, so we link
# its object files directly via $<TARGET_OBJECTS:...>.

add_executable(controller_log_tests
    parser_test.cpp
)

target_link_libraries(controller_log_tests
    PRIVATE
        controller_log
        Drogon::Drogon
        controller_warnings
)

# GTest target naming differs between system installs and FetchContent. The
# parent tests/CMakeLists.txt handles the same conditional for controller_tests.
if(TARGET GTest::gtest_main)
    target_link_libraries(controller_log_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_log_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_log_tests)
