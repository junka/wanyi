cmake_minimum_required(VERSION 3.16)
project(portable_agent_core VERSION 0.1.0 LANGUAGES CXX)

option(AGENT_BUILD_LINUX_DEMO "Build the Linux service-side demo" ON)
option(AGENT_BUILD_TESTS "Build the core tests" ON)
option(AGENT_WITH_CLAUDE "Build the Claude API inference adapter (needs libcurl)" ON)
option(AGENT_WITH_SQLITE "Build the durable SQLite task store (needs SQLite >= 3.34)" ON)

add_library(agent_core
    src/agent_core.cpp
    src/basic_rules.cpp
    src/compressor_chain.cpp
    src/realtime_bridge.cpp
    src/task_stack.cpp
    src/tool_selector.cpp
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

if(AGENT_WITH_CLAUDE)
    find_package(CURL)
    if(CURL_FOUND)
        add_library(agent_claude
            platform/claude/claude_inference.cpp
            platform/claude/claude_messages.cpp
            platform/claude/claude_router.cpp
            platform/claude/mini_json.cpp
        )
        target_include_directories(agent_claude PUBLIC platform/claude)
        target_link_libraries(agent_claude PUBLIC agent_core PRIVATE CURL::libcurl)
        target_compile_features(agent_claude PUBLIC cxx_std_17)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(agent_claude PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    else()
        message(STATUS "libcurl not found; Claude adapter disabled")
    endif()
endif()

if(AGENT_WITH_SQLITE)
    find_package(SQLite3)
    if(SQLite3_FOUND)
        # CMake 4 renamed the imported target; keep the old name for 3.16+.
        if(TARGET SQLite3::SQLite3)
            set(AGENT_SQLITE_TARGET SQLite3::SQLite3)
        else()
            set(AGENT_SQLITE_TARGET SQLite::SQLite3)
        endif()
        add_library(agent_sqlite platform/sqlite/sqlite_store.cpp)
        target_include_directories(agent_sqlite PUBLIC platform/sqlite)
        target_link_libraries(agent_sqlite PUBLIC agent_core PRIVATE ${AGENT_SQLITE_TARGET})
        target_compile_features(agent_sqlite PUBLIC cxx_std_17)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(agent_sqlite PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    else()
        message(STATUS "SQLite3 not found; SQLite store disabled")
    endif()
endif()

if(AGENT_BUILD_LINUX_DEMO)
    add_executable(agent_linux_demo app/linux_demo.cpp)
    target_link_libraries(agent_linux_demo PRIVATE agent_linux)
    if(TARGET agent_claude)
        target_link_libraries(agent_linux_demo PRIVATE agent_claude)
        target_compile_definitions(agent_linux_demo PRIVATE AGENT_HAVE_CLAUDE=1)
    endif()
    if(TARGET agent_sqlite)
        target_link_libraries(agent_linux_demo PRIVATE agent_sqlite)
        target_compile_definitions(agent_linux_demo PRIVATE AGENT_HAVE_SQLITE=1)
    endif()
endif()

if(AGENT_BUILD_TESTS)
    enable_testing()
    add_executable(agent_core_tests tests/core_tests.cpp)
    target_link_libraries(agent_core_tests PRIVATE agent_linux)
    add_test(NAME agent_core_tests COMMAND agent_core_tests)

    if(TARGET agent_sqlite AND (APPLE OR UNIX))
        add_executable(sqlite_store_tests tests/sqlite_store_tests.cpp)
        target_link_libraries(sqlite_store_tests PRIVATE
            agent_sqlite agent_linux ${AGENT_SQLITE_TARGET})
        add_test(NAME sqlite_store_tests COMMAND sqlite_store_tests)
    endif()

    if(TARGET agent_claude AND (APPLE OR UNIX))
        add_executable(claude_adapter_tests tests/claude_adapter_tests.cpp)
        target_link_libraries(claude_adapter_tests PRIVATE agent_claude)
        add_test(NAME claude_adapter_tests COMMAND claude_adapter_tests)

        # Live API test: skipped (exit 77) unless ANTHROPIC_API_KEY and
        # AGENT_E2E=1 are set. Run with: AGENT_E2E=1 ctest -L e2e
        add_executable(claude_e2e tests/claude_e2e.cpp)
        target_link_libraries(claude_e2e PRIVATE agent_claude agent_linux)
        add_test(NAME claude_e2e COMMAND claude_e2e)
        set_tests_properties(claude_e2e PROPERTIES
            LABELS e2e SKIP_RETURN_CODE 77 TIMEOUT 600)
    endif()
endif()

# Host check of the iOS bridge (ios/): the Objective-C++ AGTAgent facade and
# the NSURLSession Claude engine, built and run on macOS.
if(AGENT_BUILD_TESTS AND APPLE AND TARGET agent_sqlite)
    enable_language(OBJCXX)
    add_executable(apple_bridge_tests
        ios/Tests/bridge_tests.mm
        ios/AgentBridge/AGTAgent.mm
        platform/apple/apple_claude_inference.mm
        platform/apple/apple_claude_router.mm
        platform/apple/apple_messages_client.mm
        platform/claude/claude_messages.cpp
        platform/claude/claude_router.cpp
        platform/claude/mini_json.cpp
    )
    target_include_directories(apple_bridge_tests PRIVATE
        ios/AgentBridge platform/apple platform/claude)
    target_compile_options(apple_bridge_tests PRIVATE -fobjc-arc)
    target_link_libraries(apple_bridge_tests PRIVATE
        agent_linux agent_sqlite ${AGENT_SQLITE_TARGET} "-framework Foundation")
    add_test(NAME apple_bridge_tests COMMAND apple_bridge_tests)
endif()
