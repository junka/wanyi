cmake_minimum_required(VERSION 3.16)
project(portable_agent_core VERSION 0.1.0 LANGUAGES CXX)

option(AGENT_BUILD_LINUX_DEMO "Build the Linux service-side demo" ON)
option(AGENT_BUILD_TESTS "Build the core tests" ON)

add_library(agent_core
    src/agent_core.cpp
    src/basic_rules.cpp
    src/realtime_bridge.cpp
    src/task_stack.cpp
)
target_include_directories(agent_core PUBLIC include)
target_compile_features(agent_core PUBLIC cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(agent_core PRIVATE
        -Wall -Wextra -Wpedantic -Wconversion -Wshadow
        -fno-exceptions
    )
endif()

if(AGENT_BUILD_LINUX_DEMO OR AGENT_BUILD_TESTS)
    add_library(agent_linux
        platform/linux/linux_adapters.cpp
        platform/linux/realtime_loopback.cpp
    )
    target_include_directories(agent_linux PUBLIC include platform/linux)
    target_link_libraries(agent_linux PUBLIC agent_core)
    target_compile_features(agent_linux PUBLIC cxx_std_17)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(agent_linux PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(AGENT_BUILD_LINUX_DEMO)
    add_executable(agent_linux_demo app/linux_demo.cpp)
    target_link_libraries(agent_linux_demo PRIVATE agent_linux)
endif()

if(AGENT_BUILD_TESTS)
    enable_testing()
    add_executable(agent_core_tests tests/core_tests.cpp)
    target_link_libraries(agent_core_tests PRIVATE agent_linux)
    add_test(NAME agent_core_tests COMMAND agent_core_tests)
endif()
