# The app module's native build: the portable library (android/CMakeLists.txt)
# plus the JNI boundary, linked into libwanyi_agent.so.
#
#   cmake -S android/app -B build-android-app \
#     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26
#
# Gradle drives this through externalNativeBuild; see app/build.gradle.kts.
# No JDK is needed: jni.h comes from the NDK sysroot.
cmake_minimum_required(VERSION 3.21)
project(wanyi_agent_app LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    message(FATAL_ERROR "Configure with the NDK toolchain and -DANDROID_ABI=...")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# jni.h comes from the NDK sysroot, which every Android build already has on
# its include path; it is the header the app actually runs against (it differs
# from the desktop JDK's, e.g. AttachCurrentThread takes JNIEnv**). Pass
# -DJAVA_INCLUDE_DIR=<jdk>/include only to compile against a JDK's jni.h instead.
set(JAVA_INCLUDE_DIR "" CACHE PATH "Optional JDK include directory holding jni.h (default: NDK sysroot)")
set(WANYI_JNI_INCLUDE_DIRS "")
if(JAVA_INCLUDE_DIR)
    if(NOT EXISTS "${JAVA_INCLUDE_DIR}/jni.h")
        message(FATAL_ERROR "JAVA_INCLUDE_DIR=${JAVA_INCLUDE_DIR} has no jni.h")
    endif()
    # jni_md.h lives in a per-host subdirectory of the JDK include dir.
    if(CMAKE_HOST_APPLE)
        set(WANYI_JNI_INCLUDE_DIRS ${JAVA_INCLUDE_DIR} ${JAVA_INCLUDE_DIR}/darwin)
    else()
        set(WANYI_JNI_INCLUDE_DIRS ${JAVA_INCLUDE_DIR} ${JAVA_INCLUDE_DIR}/linux)
    endif()
endif()

# The portable library: same source list as the host build, with SQLite when an
# amalgamation is supplied (the NDK has no public sqlite3 headers).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/.. ${CMAKE_CURRENT_BINARY_DIR}/port)
# That call defines wanyi_agent plus the WANYI_WITH_* options; the app target
# below links it.

add_library(wanyi_agent_jni SHARED
    ${CMAKE_CURRENT_LIST_DIR}/../AgentBridge/wanyi_agent_jni.cpp
)
target_include_directories(wanyi_agent_jni PRIVATE
    ${WANYI_JNI_INCLUDE_DIRS}
    ${CMAKE_CURRENT_LIST_DIR}/../AgentBridge
)
target_link_libraries(wanyi_agent_jni PRIVATE wanyi_agent)
set_target_properties(wanyi_agent_jni PROPERTIES
    OUTPUT_NAME wanyi_agent
    POSITION_INDEPENDENT_CODE ON
)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(wanyi_agent_jni PRIVATE -Wall -Wextra -Werror)
endif()
