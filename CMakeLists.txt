cmake_minimum_required(VERSION 3.20)
project(tickdiff VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(tickdiff_core STATIC src/tickdiff.cpp)
target_include_directories(tickdiff_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(MSVC)
    target_compile_options(tickdiff_core PUBLIC /W4 /permissive-)
else()
    target_compile_options(tickdiff_core PUBLIC -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(tickdiff src/main.cpp)
target_link_libraries(tickdiff PRIVATE tickdiff_core)

include(CTest)
if(BUILD_TESTING)
    add_executable(tickdiff_tests tests/test_tickdiff.cpp)
    target_link_libraries(tickdiff_tests PRIVATE tickdiff_core)
    add_test(NAME tickdiff_unit_suite COMMAND tickdiff_tests)
endif()
