# Android port of the wanyi agent: the portable core and its host adapters as
# one static library that the Kotlin/JNI facade links into the app's
# libwanyi_agent.so.
#
#   cmake --preset android -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26
#
# Configuring needs the NDK (ANDROID_NDK_HOME, or ANDROID_NDK_ROOT). The host
# build of the same sources is verified by the root ctest suite; this file only
# adds the platform bits a device build needs:
#
#   - libcurl: Android has none in its public NDK, so the port supplies one
#     (see CURL below). Without it, configure -DWANYI_WITH_HTTP=OFF and the
#     shell falls back to the offline stub backend.
#   - SQLite: the NDK exports sqlite3 without its headers, so vendor the
#     amalgamation and configure with -DSQLITE3_AMALGAMATION=<path to
#     sqlite3.c>. Without it, configure -DWANYI_WITH_SQLITE=OFF (tasks stay in
#     memory).
#   - mDNS discovery: the NDK has no dns_sd.h. The link layer then runs in its
#     documented fallback mode (manual glasses address), and the app discovers
#     the glasses with Android's NsdManager and passes the host in. Nothing in
#     the core changes; discovery_available() simply reports false.
#
# The resulting static library exposes only the C++ interfaces; the JNI facade
# (android/AgentBridge, Kotlin side of AGTAgent.h) owns the Java boundary, the
# core thread and the Android platform services.
cmake_minimum_required(VERSION 3.21)
project(wanyi_agent_android LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    message(FATAL_ERROR
        "Configure with the NDK toolchain: cmake -S android -B build-android "
        "-DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake "
        "-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(WANYI_WITH_HTTP "Build the libcurl transport, engines and model router" ON)
option(WANYI_WITH_SQLITE "Build the durable SQLite store" ON)
option(WANYI_WITH_LINK "Build the SoC <-> phone link" ON)
set(SQLITE3_AMALGAMATION "" CACHE FILEPATH
    "Path to a vendored sqlite3.c (the NDK has no public sqlite3 headers)")

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/port_library.cmake)

if(WANYI_WITH_SQLITE)
    if(SQLITE3_AMALGAMATION AND EXISTS ${SQLITE3_AMALGAMATION})
        add_library(sqlite3 STATIC ${SQLITE3_AMALGAMATION})
        # The amalgamation ships sqlite3.c next to sqlite3.h; point the include
        # at that directory (not this one), or the store cannot find the header.
        get_filename_component(SQLITE3_AMALGAMATION_DIR ${SQLITE3_AMALGAMATION} DIRECTORY)
        target_include_directories(sqlite3 PUBLIC ${SQLITE3_AMALGAMATION_DIR})
        # Same options the host build relies on: FTS5 trigram substring search,
        # WAL and fullfsync (docs/storage.md).
        target_compile_definitions(sqlite3 PUBLIC SQLITE_ENABLE_FTS5=1)
    else()
        message(WARNING
            "WANYI_WITH_SQLITE is ON but SQLITE3_AMALGAMATION is empty or missing; "
            "building without durable storage (tasks stay in memory).")
        set(WANYI_WITH_SQLITE OFF)
    endif()
endif()

if(WANYI_WITH_HTTP)
    find_package(CURL QUIET)
    if(NOT CURL_FOUND)
        message(WARNING
            "libcurl not found for Android; building without it. The app falls back to "
            "the offline stub backend. Cross-compile libcurl for the target ABI and set "
            "CMAKE_PREFIX_PATH, or configure -DWANYI_WITH_HTTP=OFF.")
        set(WANYI_WITH_HTTP OFF)
    endif()
endif()

set(WANYI_PORT_OPTIONS)
if(WANYI_WITH_SQLITE)
    list(APPEND WANYI_PORT_OPTIONS WITH_SQLITE)
endif()
if(WANYI_WITH_HTTP)
    list(APPEND WANYI_PORT_OPTIONS WITH_HTTP)
endif()
if(WANYI_WITH_LINK)
    list(APPEND WANYI_PORT_OPTIONS WITH_LINK)
    # The app facade (platform/android) needs the link and, for its model
    # backends, HTTP; without HTTP it still builds against the offline stub.
    list(APPEND WANYI_PORT_OPTIONS WITH_ANDROID)
endif()

wanyi_add_port_library(wanyi_agent ${WANYI_PORT_OPTIONS})
# Static library code is already compiled with -fPIC via the Android toolchain,
# but make it explicit so it can be linked into libwanyi_agent.so.
set_target_properties(wanyi_agent PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The JNI facade (android/AgentBridge) links this library plus Java, and gets
# the JNI headers from the Gradle build. Keeping JNI out of this library means
# no JNIEnv* ever crosses into the core.

# Report what a device build actually contains, so a silently reduced build is
# visible at configure time rather than at runtime.
message(STATUS "wanyi_agent (Android): http=${WANYI_WITH_HTTP} sqlite=${WANYI_WITH_SQLITE} link=${WANYI_WITH_LINK}")
