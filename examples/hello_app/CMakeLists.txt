cmake_minimum_required(VERSION 3.16)
project(hello_app CXX)

# An example glasses app plugin (docs/glasses-sim.md §4b). It builds against the
# glasses SDK and produces a shared library the simulator dlopen's.
#
# Two ways to point at the SDK:
#
#   1. Installed (recommended): build and install wanyi once, then
#        cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/wanyi/install
#      find_package(glasses_sdk) gives the headers and glasses_sdk::sdk.
#
#   2. In-tree (no install): point WANYI_SDK_ROOT at the wanyi build dir that
#      has libglasses_ui.so, and the headers are taken from the source tree.
#        cmake -S . -B build -DWANYI_SDK_ROOT=/path/to/wanyi/build-core
#
# This example uses (2) by default so it builds without a separate install step;
# (1) is what a third party would do.

set(WANYI_SDK_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../build-core" CACHE PATH
    "wanyi build directory containing libglasses_ui.so (in-tree mode)")
set(WANYI_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." CACHE PATH "Path to the wanyi source tree")

# Prefer an installed SDK package when one is reachable.
find_package(glasses_sdk QUIET)

if(TARGET glasses_sdk::sdk)
    # Installed SDK: find_package gave us the headers and the UI target.
    set(GLASSES_SDK_LINK glasses_sdk::sdk)
else()
    # In-tree: take the headers from the source tree and link the built UI lib.
    add_library(glasses_sdk INTERFACE)
    target_include_directories(glasses_sdk INTERFACE
        ${WANYI_ROOT}/include             # glasses/app.hpp, glasses/plugin.hpp
        ${WANYI_ROOT}/include/agent       # agent/types.hpp (AgentResponse for on_reply)
        ${WANYI_ROOT}/sim/glasses         # app_api.hpp, sensors.hpp, sim_types.hpp
        ${WANYI_ROOT}/platform/glasses_ui # hud_ui.hpp, hud_layout.hpp
        ${WANYI_ROOT}/platform/link       # nav_link.hpp, workout_link.hpp
    )
    target_compile_features(glasses_sdk INTERFACE cxx_std_17)
    if(NOT EXISTS "${WANYI_SDK_ROOT}/libglasses_ui.so")
        message(FATAL_ERROR
            "libglasses_ui.so not found in ${WANYI_SDK_ROOT}. "
            "Build wanyi first (cmake --build <wanyi-build> -j), or set "
            "WANYI_SDK_ROOT / use an installed SDK (-DCMAKE_PREFIX_PATH=...).")
    endif()
    set(GLASSES_SDK_LINK glasses_sdk "${WANYI_SDK_ROOT}/libglasses_ui.so")
endif()

# The plugin: a shared library exporting wanyi_app_descriptor().
add_library(hello_app SHARED main.cpp)
target_link_libraries(hello_app PRIVATE ${GLASSES_SDK_LINK})
set_target_properties(hello_app PROPERTIES
    OUTPUT_NAME hello_app
    PREFIX "lib"
)