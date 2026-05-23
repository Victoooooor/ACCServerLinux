# SPDX-License-Identifier: Apache-2.0
#
# GTest binary covering src/wiring/ — currently just the
# NetholderRecovery long-running recovery loop. Reconciler + bootstrap
# + spa_fallback are exercised indirectly via the higher-level handler
# and integration tests; add direct tests here as those gain test
# seams.

add_executable(controller_wiring_tests
    netholder_recovery_test.cpp
)

target_link_libraries(controller_wiring_tests
    PRIVATE
        controller_core
        controller_api_instances
        controller_docker
        Drogon::Drogon
        controller_warnings
)

if(TARGET GTest::gtest_main)
    target_link_libraries(controller_wiring_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_wiring_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_wiring_tests)
