# The portable library a mobile/SoC port links against: the agent core, the
# model protocol mappings, the glasses link, the shared libcurl transport and
# the verification adapters that iOS already ships (platform/linux, despite the
# name, is portable host code -- see ios/CMakeLists.txt).
#
#   wanyi_add_port_library(<target> [WITH_LINK] [WITH_HTTP] [WITH_SQLITE] [WITH_ANDROID])
#
# WITH_LINK   the SoC <-> phone link and the phone-side backends (POSIX TCP,
#             mDNS discovery where dns_sd.h exists; otherwise manual address)
# WITH_HTTP   the libcurl transport, its inference engines and the model router
# WITH_SQLITE the durable SQLite store; the caller must supply a sqlite3
#             target (find_package(SQLite3), or a vendored amalgamation on
#             Android, which ships no public sqlite3 headers)
# WITH_ANDROID the portable Android app facade (platform/android), which
#             requires WITH_LINK
#
# Every port that uses this shares one source list, so the Android and iOS
# builds cannot drift apart. The core stays dependency-free: adding this
# library never changes agent_core's own dependency set.

set(WANYI_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)

set(WANYI_PORT_CORE_SOURCES
    ${WANYI_ROOT}/src/agent_core.cpp
    ${WANYI_ROOT}/src/basic_rules.cpp
    ${WANYI_ROOT}/src/capability.cpp
    ${WANYI_ROOT}/src/compressor_chain.cpp
    ${WANYI_ROOT}/src/realtime_bridge.cpp
    ${WANYI_ROOT}/src/task_stack.cpp
    ${WANYI_ROOT}/src/tool_selector.cpp
    ${WANYI_ROOT}/platform/prompt/boundary_prompt.cpp
    ${WANYI_ROOT}/platform/linux/linux_adapters.cpp
    ${WANYI_ROOT}/platform/claude/claude_messages.cpp
    ${WANYI_ROOT}/platform/claude/claude_router.cpp
    ${WANYI_ROOT}/platform/claude/mini_json.cpp
    ${WANYI_ROOT}/platform/openai/openai_chat.cpp
)

set(WANYI_PORT_LINK_SOURCES
    ${WANYI_ROOT}/platform/link/link_codec.cpp
    ${WANYI_ROOT}/platform/link/link_crypto.cpp
    ${WANYI_ROOT}/platform/link/link_discovery.cpp
    ${WANYI_ROOT}/platform/link/link_endpoint.cpp
    ${WANYI_ROOT}/platform/link/link_noise.cpp
    ${WANYI_ROOT}/platform/link/link_rpc.cpp
    ${WANYI_ROOT}/platform/link/pairing_store.cpp
    ${WANYI_ROOT}/platform/link/phone_context.cpp
    ${WANYI_ROOT}/platform/link/phone_lookup.cpp
    ${WANYI_ROOT}/platform/link/phone_apps.cpp
    ${WANYI_ROOT}/platform/link/ancs.cpp
    ${WANYI_ROOT}/platform/link/ancs_session.cpp
    ${WANYI_ROOT}/platform/link/notify_filter.cpp
    ${WANYI_ROOT}/platform/link/phone_notice.cpp
    ${WANYI_ROOT}/platform/link/nav_link.cpp
    ${WANYI_ROOT}/platform/link/map_service.cpp
    ${WANYI_ROOT}/platform/link/workout_link.cpp
    ${WANYI_ROOT}/platform/link/capabilities.cpp
    ${WANYI_ROOT}/platform/link/third_party/monocypher/monocypher.c
)
set(WANYI_PORT_HTTP_SOURCES
    ${WANYI_ROOT}/platform/http/http_client.cpp
    ${WANYI_ROOT}/platform/http/http_router.cpp
)

set(WANYI_PORT_SQLITE_SOURCES
    ${WANYI_ROOT}/platform/sqlite/sqlite_store.cpp
)

# The libcurl inference engines live beside their protocol mappings.
set(WANYI_PORT_ENGINE_SOURCES
    ${WANYI_ROOT}/platform/claude/claude_inference.cpp
    ${WANYI_ROOT}/platform/openai/openai_inference.cpp
)

# The portable Android facade (platform/android): the C++ half of the iOS
# bridge. Needs the link (for its link and phone-tool types) and the SQLite
# store when compiled in; the HTTP engines are optional and guarded by
# WANYI_WITH_HTTP in the source.
set(WANYI_PORT_ANDROID_SOURCES
    ${WANYI_ROOT}/platform/android/android_agent.cpp
)

function(wanyi_add_port_library target)
    cmake_parse_arguments(PORT "WITH_LINK;WITH_HTTP;WITH_SQLITE;WITH_ANDROID" "" "" ${ARGN})
    set(sources ${WANYI_PORT_CORE_SOURCES})
    set(link_libs "")
    set(public_defs "")
    set(include_dirs
        ${WANYI_ROOT}/include
        ${WANYI_ROOT}/platform/linux
        ${WANYI_ROOT}/platform/prompt
        ${WANYI_ROOT}/platform/claude
        ${WANYI_ROOT}/platform/openai
    )
    if(PORT_WITH_LINK)
        list(APPEND sources ${WANYI_PORT_LINK_SOURCES})
        list(APPEND include_dirs ${WANYI_ROOT}/platform/link
             ${WANYI_ROOT}/platform/link/third_party/monocypher)
        find_package(Threads REQUIRED)
        list(APPEND link_libs Threads::Threads)
        list(APPEND public_defs WANYI_WITH_LINK=1)
    endif()
    if(PORT_WITH_HTTP)
        find_package(CURL REQUIRED)
        list(APPEND sources ${WANYI_PORT_HTTP_SOURCES} ${WANYI_PORT_ENGINE_SOURCES})
        list(APPEND include_dirs ${WANYI_ROOT}/platform/http)
        list(APPEND link_libs CURL::libcurl)
        list(APPEND public_defs WANYI_WITH_HTTP=1)
    endif()
    if(PORT_WITH_SQLITE)
        list(APPEND sources ${WANYI_PORT_SQLITE_SOURCES})
        list(APPEND include_dirs ${WANYI_ROOT}/platform/sqlite)
        list(APPEND public_defs WANYI_WITH_SQLITE=1)
    endif()

    add_library(${target} ${sources})
    # Monocypher is C; the port project enables only CXX. It compiles as
    # C++98+, so force the language on that one source.
    set_source_files_properties(${WANYI_ROOT}/platform/link/third_party/monocypher/monocypher.c
        PROPERTIES LANGUAGE CXX)
    target_include_directories(${target} PUBLIC ${include_dirs})
    target_compile_features(${target} PUBLIC cxx_std_17)
    target_link_libraries(${target} PUBLIC ${link_libs})
    if(public_defs)
        target_compile_definitions(${target} PUBLIC ${public_defs})
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
    if(PORT_WITH_ANDROID)
        if(NOT PORT_WITH_LINK)
            message(FATAL_ERROR
                "wanyi_add_port_library(${target} WITH_ANDROID) needs WITH_LINK "
                "(the facade uses the link and phone-tool types).")
        endif()
        # Added after the target exists; the compile definitions above apply.
        target_sources(${target} PRIVATE ${WANYI_PORT_ANDROID_SOURCES})
        target_include_directories(${target} PUBLIC ${WANYI_ROOT}/platform/android)
        target_compile_definitions(${target} PUBLIC WANYI_WITH_ANDROID=1)
    endif()
    if(PORT_WITH_SQLITE)
        # The port supplies sqlite3: an imported target on host builds, the
        # vendored amalgamation on Android.
        if(TARGET SQLite3::SQLite3)
            target_link_libraries(${target} PRIVATE SQLite3::SQLite3)
        elseif(TARGET SQLite::SQLite3)
            target_link_libraries(${target} PRIVATE SQLite::SQLite3)
        elseif(TARGET sqlite3)
            target_link_libraries(${target} PRIVATE sqlite3)
        else()
            message(FATAL_ERROR
                "wanyi_add_port_library(${target} WITH_SQLITE): no sqlite3 target. "
                "find_package(SQLite3) first, or vendor the amalgamation as target sqlite3.")
        endif()
    endif()
    message(STATUS "wanyi_add_port_library(${target}): link=${PORT_WITH_LINK} "
                   "http=${PORT_WITH_HTTP} sqlite=${PORT_WITH_SQLITE} "
                   "android=${PORT_WITH_ANDROID}")
endfunction()
