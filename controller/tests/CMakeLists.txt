# Test harness for the controller.
#
# Uses GoogleTest. Prefers a system install; falls back to FetchContent if
# not available so a fresh CI box can still build with no extra setup.

include(CTest)

find_package(GTest CONFIG QUIET)
if(NOT GTest_FOUND)
    message(STATUS "GTest not found — fetching v1.15.2 via FetchContent")
    include(FetchContent)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.15.2
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(googletest)
endif()

add_executable(controller_tests
    smoke_test.cpp
)
target_link_libraries(controller_tests
    PRIVATE
        controller_core
        controller_warnings
)
if(TARGET GTest::gtest_main)
    target_link_libraries(controller_tests PRIVATE GTest::gtest_main)
else()
    target_link_libraries(controller_tests PRIVATE gtest_main)
endif()

include(GoogleTest)
gtest_discover_tests(controller_tests)

# Feature-specific test subdirs.
add_subdirectory(log)
add_subdirectory(instance)
add_subdirectory(docker)
add_subdirectory(db)
add_subdirectory(auth)
add_subdirectory(lazytainer)
add_subdirectory(ws)
add_subdirectory(api/instances)
add_subdirectory(api/audit)
add_subdirectory(wiring)
