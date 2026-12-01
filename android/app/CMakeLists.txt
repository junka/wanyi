# The app module's native build: the portable library (android/CMakeLists.txt)
# plus the JNI boundary, linked into libwanyi_agent.so.
#
#   cmake -S android/app -B build-android-app \
#     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 \
#     -DJAVA_INCLUDE_DIR=/path/to/jdk/include
#
# Gradle drives this through externalNativeBuild; see app/build.gradle.kts.
# JAVA_INCLUDE_DIR must be the JDK's include directory (the one holding jni.h);
# include/linux (or include/darwin on a Mac host) is added from it.
cmake_minimum_required(VERSION 3.21)
project(wanyi_agent_app LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    message(FATAL_ERROR "Configure with the NDK toolchain and -DANDROID_ABI=...")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(JAVA_INCLUDE_DIR "" CACHE PATH "JDK include directory holding jni.h")
if(NOT JAVA_INCLUDE_DIR)
    # Gradle passes the JDK include directory differently depending on AGP
    # version; fall back to the JVM CMake itself is running under, then to
    # JAVA_HOME. Failing here would be clearer than a missing jni.h later, so
    # name every place we looked.
    if(DEFINED ENV{JAVA_HOME} AND EXISTS "$ENV{JAVA_HOME}/include/jni.h")
        set(JAVA_INCLUDE_DIR "$ENV{JAVA_HOME}/include")
    else()
        file(GLOB _jvms "/usr/lib/jvm/*/include/jni.h")
        if(_jvms)
            list(GET _jvms 0 _jni_h)
            get_filename_component(JAVA_INCLUDE_DIR "${_jni_h}" DIRECTORY)
        endif()
    endif()
endif()
if(NOT JAVA_INCLUDE_DIR OR NOT EXISTS "${JAVA_INCLUDE_DIR}/jni.h")
    message(FATAL_ERROR
        "Cannot find jni.h. Pass -DJAVA_INCLUDE_DIR=<jdk>/include, set "
        "JAVA_HOME, or install a JDK under /usr/lib/jvm.")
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
    ${JAVA_INCLUDE_DIR}
    ${JAVA_INCLUDE_DIR}/linux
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
