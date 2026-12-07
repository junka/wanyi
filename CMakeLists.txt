cmake_minimum_required(VERSION 3.16)
project(portable_agent_core VERSION 0.1.0 LANGUAGES CXX)

option(AGENT_BUILD_LINUX_DEMO "Build the Linux service-side demo" ON)
option(AGENT_BUILD_TESTS "Build the core tests" ON)
option(AGENT_WITH_CLAUDE "Build the Claude API inference adapter (needs libcurl)" ON)
option(AGENT_WITH_SQLITE "Build the durable SQLite task store (needs SQLite >= 3.34)" ON)
# Build the port source list (cmake/port_library.cmake) as one library on the
# host, with every optional layer, plus a wiring check. This is what
# android/CMakeLists.txt links; verifying it here means the port cannot drift
# from the sources this build tests.
option(AGENT_BUILD_PORT_LIBRARY "Build and check the shared port source list (cmake/port_library.cmake)" OFF)

add_library(agent_core
    src/agent_core.cpp
    src/basic_rules.cpp
    src/capability.cpp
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

# Model API mappings without a transport: Claude Messages and the
# OpenAI-compatible Chat Completions dialect (DeepSeek, Qwen, Kimi, GLM,
# Ollama, ...). Apple platforms send them over NSURLSession, Linux over curl.
add_library(agent_llm
    platform/claude/claude_messages.cpp
    platform/claude/claude_router.cpp
    platform/claude/mini_json.cpp
    platform/openai/openai_chat.cpp
)
target_include_directories(agent_llm PUBLIC platform/claude platform/openai)
target_link_libraries(agent_llm PUBLIC agent_core)
target_compile_features(agent_llm PUBLIC cxx_std_17)

# SoC <-> phone link (docs/soc-link.md): POSIX TCP, pairing, RPC adapters,
# mDNS discovery where dns_sd.h exists (Apple; avahi-compat on Linux).
find_package(Threads REQUIRED)
add_library(agent_link
    platform/link/link_codec.cpp
    platform/link/link_crypto.cpp
    platform/link/link_discovery.cpp
    platform/link/link_endpoint.cpp
    platform/link/link_noise.cpp
    platform/link/link_rpc.cpp
    platform/link/pairing_store.cpp
    platform/link/phone_agent.cpp
    platform/link/phone_context.cpp
    platform/link/phone_lookup.cpp
    platform/link/ancs.cpp
    platform/link/ancs_session.cpp
    platform/link/notify_filter.cpp
    platform/link/phone_notice.cpp
    platform/link/nav_link.cpp
    platform/link/map_service.cpp
    platform/link/workout_link.cpp
    platform/link/capabilities.cpp
    platform/link/third_party/monocypher/monocypher.c
)
# Monocypher is C, but this project enables only CXX. It compiles as C++98+;
# set the language explicitly so CMake does not skip it in a CXX-only build.
set_source_files_properties(platform/link/third_party/monocypher/monocypher.c
    PROPERTIES LANGUAGE CXX)
target_include_directories(agent_link PUBLIC platform/link)
target_include_directories(agent_link PRIVATE platform/link/third_party/monocypher)
target_link_libraries(agent_link PUBLIC agent_llm Threads::Threads)
target_compile_features(agent_link PUBLIC cxx_std_17)
if(NOT APPLE)
    find_path(AGENT_DNSSD_INCLUDE dns_sd.h PATH_SUFFIXES avahi-compat-libdns_sd)
    find_library(AGENT_DNSSD_LIBRARY dns_sd)
    if(AGENT_DNSSD_INCLUDE AND AGENT_DNSSD_LIBRARY)
        target_include_directories(agent_link PRIVATE ${AGENT_DNSSD_INCLUDE})
        target_link_libraries(agent_link PRIVATE ${AGENT_DNSSD_LIBRARY})
    else()
        message(STATUS "dns_sd not found; link discovery disabled (manual address only)")
    endif()
endif()

foreach(target agent_llm agent_link)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endforeach()

if(AGENT_WITH_CLAUDE)
    find_package(CURL)
    if(CURL_FOUND)
        # libcurl model adapters: Claude Messages and OpenAI-compatible.
        add_library(agent_claude
            platform/claude/claude_inference.cpp
            platform/openai/openai_inference.cpp
        )
        target_link_libraries(agent_claude PUBLIC agent_llm PRIVATE CURL::libcurl)
        target_compile_features(agent_claude PUBLIC cxx_std_17)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(agent_claude PRIVATE -Wall -Wextra -Wpedantic)
        endif()

        # The shared libcurl transport and the model-backed task router on top
        # of it (platform/http): the host counterpart of Apple's NSURLSession
        # client. Android, Linux and SoC ports use this instead of the Apple
        # adapters; see docs/porting.md.
        add_library(agent_http
            platform/http/http_client.cpp
            platform/http/http_router.cpp
        )
        target_include_directories(agent_http PUBLIC platform/http)
        target_link_libraries(agent_http PUBLIC agent_llm PRIVATE CURL::libcurl)
        target_compile_features(agent_http PUBLIC cxx_std_17)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(agent_http PRIVATE -Wall -Wextra -Wpedantic)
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

    # The glasses side of the link, for self-tests against the phone app.
    add_executable(wanyi_soc_sim app/soc_sim.cpp)
    target_link_libraries(wanyi_soc_sim PRIVATE agent_link agent_linux)
endif()

# Phone notifications over Bluetooth ANCS on the glasses' SoC (docs/phone-notify.md):
# BlueZ over D-Bus (GDBus). Linux only.
option(AGENT_WITH_BLUEZ "Build the BlueZ ANCS backend and wanyi_ancs (Linux, gio-2.0)" ON)
if(AGENT_WITH_BLUEZ AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(GIO IMPORTED_TARGET gio-2.0 gio-unix-2.0)
    endif()
    if(GIO_FOUND)
        add_library(agent_bluez platform/linux/bluez_ancs.cpp)
        target_include_directories(agent_bluez PUBLIC platform/linux)
        target_link_libraries(agent_bluez PUBLIC agent_link PkgConfig::GIO)
        target_compile_features(agent_bluez PUBLIC cxx_std_17)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(agent_bluez PRIVATE -Wall -Wextra)
        endif()
        add_executable(wanyi_ancs app/ancs_daemon.cpp)
        target_link_libraries(wanyi_ancs PRIVATE agent_bluez)
        message(STATUS "BlueZ ANCS backend: wanyi_ancs")
    else()
        message(STATUS "gio-2.0 not found; BlueZ ANCS backend disabled")
    endif()
endif()

# AI glasses simulator (docs/glasses-sim.md): MCU + SoC + MIPI camera, the
# app API and sample apps; the phone link and cloud models as backends.
if(AGENT_BUILD_LINUX_DEMO OR AGENT_BUILD_TESTS)
    add_library(glasses_sim
        sim/glasses/actions.cpp
        sim/glasses/app_network.cpp
        sim/glasses/camera.cpp
        sim/glasses/devices.cpp
        sim/glasses/frame_source.cpp
        sim/glasses/glasses_simulator.cpp
        sim/glasses/imu.cpp
        sim/glasses/ipc.cpp
        sim/glasses/hud_ui.cpp
        sim/glasses/hud_layout.cpp
        sim/glasses/hud_map.cpp
        sim/glasses/hud_caption.cpp
    sim/glasses/hud_run.cpp
        sim/glasses/hud_raster.cpp
        sim/glasses/microled_panel.cpp
        sim/glasses/jpeg.cpp
        sim/glasses/llama_server.cpp
        sim/glasses/location_replay.cpp
        sim/glasses/mcu_node.cpp
        sim/glasses/notify_center.cpp
        sim/glasses/models.cpp
        sim/glasses/navigation_replay.cpp
        sim/glasses/ocr.cpp
        sim/glasses/person_detector.cpp
        sim/glasses/phone_sim.cpp
        sim/glasses/power.cpp
        sim/glasses/sample_apps.cpp
        sim/glasses/scenario.cpp
        sim/glasses/sensors.cpp
        sim/glasses/scene_taxonomy.cpp
        sim/glasses/session_bundle.cpp
        sim/glasses/sim_types.cpp
        sim/glasses/soc_node.cpp
        sim/glasses/tiered_inference.cpp
        sim/glasses/viewer.cpp
        sim/glasses/viewer_page.cpp
        sim/glasses/video_encoder.cpp
        sim/glasses/vlm_prompts.cpp
    )
    target_include_directories(glasses_sim PUBLIC sim/glasses)
    # The viewer's JPEG encoder is hot; keep it usable in Debug/ASan builds.
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(sim/glasses/jpeg.cpp PROPERTIES COMPILE_OPTIONS "-O2")
    endif()
    target_link_libraries(glasses_sim PUBLIC agent_link agent_linux)
    # Optional real MCU model on the host (ST model zoo ONNX via ONNX Runtime).
    # Optional QR decoding on the SoC (zxing-cpp, Apache-2.0).
    option(AGENT_WITH_ZXING "Decode QR codes in the glasses simulator" ON)
    if(AGENT_WITH_ZXING)
        find_package(ZXing CONFIG QUIET)
        if(TARGET ZXing::ZXing)
            target_link_libraries(glasses_sim PRIVATE ZXing::ZXing)
            target_compile_definitions(glasses_sim PRIVATE AGENT_HAVE_ZXING=1)
            message(STATUS "glasses simulator: QR decoding with zxing-cpp")
        endif()
    endif()
    option(AGENT_WITH_ONNXRUNTIME "Run real tiny models in the glasses simulator" ON)
    if(AGENT_WITH_ONNXRUNTIME)
        find_package(onnxruntime CONFIG QUIET)
        if(TARGET onnxruntime::onnxruntime)
            target_link_libraries(glasses_sim PRIVATE onnxruntime::onnxruntime)
            target_compile_definitions(glasses_sim PRIVATE AGENT_HAVE_ONNXRUNTIME=1)
        else()
            message(STATUS "ONNX Runtime not found; glasses simulator without --mcu-model")
        endif()
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(glasses_sim PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(AGENT_BUILD_LINUX_DEMO)
    add_executable(wanyi_glasses_sim app/glasses_sim.cpp)
    target_link_libraries(wanyi_glasses_sim PRIVATE glasses_sim)
    if(TARGET agent_claude)
        target_link_libraries(wanyi_glasses_sim PRIVATE agent_claude)
        target_compile_definitions(wanyi_glasses_sim PRIVATE AGENT_HAVE_CURL=1)
    endif()
    # Optional native window (--window): SDL3 + SDL3_ttf.
    option(AGENT_WITH_SDL3 "Build the glasses simulator's SDL3 window" ON)
    if(AGENT_WITH_SDL3)
        find_package(SDL3 CONFIG QUIET)
        find_package(SDL3_ttf CONFIG QUIET)
        if(TARGET SDL3::SDL3 AND TARGET SDL3_ttf::SDL3_ttf)
            target_sources(wanyi_glasses_sim PRIVATE sim/glasses/sdl_display.cpp)
            target_link_libraries(wanyi_glasses_sim PRIVATE SDL3_ttf::SDL3_ttf SDL3::SDL3)
            target_compile_definitions(wanyi_glasses_sim PRIVATE AGENT_HAVE_SDL3=1)
        else()
            message(STATUS "SDL3/SDL3_ttf not found; glasses simulator without --window")
        endif()
    endif()
endif()

if(AGENT_BUILD_TESTS)
    enable_testing()
    add_executable(agent_core_tests tests/core_tests.cpp)
    target_link_libraries(agent_core_tests PRIVATE agent_linux)
    add_test(NAME agent_core_tests COMMAND agent_core_tests)

    add_executable(openai_chat_tests tests/openai_chat_tests.cpp)
    target_link_libraries(openai_chat_tests PRIVATE agent_llm)
    add_test(NAME openai_chat_tests COMMAND openai_chat_tests)

    add_executable(glasses_sim_tests tests/glasses_sim_tests.cpp)
    target_link_libraries(glasses_sim_tests PRIVATE glasses_sim)
    target_compile_definitions(glasses_sim_tests PRIVATE AGENT_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME glasses_sim_tests COMMAND glasses_sim_tests)

    if(APPLE OR UNIX)
        add_executable(link_tests tests/link_tests.cpp)
        target_link_libraries(link_tests PRIVATE agent_link agent_linux)
        add_test(NAME link_tests COMMAND link_tests)
    endif()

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

        # The shared libcurl transport and the router built on it.
        add_executable(http_router_tests tests/http_router_tests.cpp)
        target_link_libraries(http_router_tests PRIVATE agent_http)
        add_test(NAME http_router_tests COMMAND http_router_tests)

        # Live API test: skipped (exit 77) unless ANTHROPIC_API_KEY and
        # AGENT_E2E=1 are set. Run with: AGENT_E2E=1 ctest -L e2e
        add_executable(claude_e2e tests/claude_e2e.cpp)
        target_link_libraries(claude_e2e PRIVATE agent_claude agent_linux)
        add_test(NAME claude_e2e COMMAND claude_e2e)
        set_tests_properties(claude_e2e PROPERTIES
            LABELS e2e SKIP_RETURN_CODE 77 TIMEOUT 600)
    endif()
endif()

# Host check of the shared port source list (cmake/port_library.cmake), which
# android/CMakeLists.txt links: every optional layer compiled together.
if(AGENT_BUILD_PORT_LIBRARY)
    # One library from the source list android/CMakeLists.txt links, with every
    # optional layer this build found, plus a check that each one is present.
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/port_library.cmake)
    set(WANYI_PORT_CHECK_OPTIONS)
    if(TARGET agent_sqlite)
        list(APPEND WANYI_PORT_CHECK_OPTIONS WITH_SQLITE)
    endif()
    if(TARGET agent_http)
        list(APPEND WANYI_PORT_CHECK_OPTIONS WITH_HTTP)
    endif()
    if(APPLE OR UNIX)
        list(APPEND WANYI_PORT_CHECK_OPTIONS WITH_LINK)
    endif()
    if(TARGET agent_http AND (APPLE OR UNIX))
        # The portable Android facade: same sources a device build compiles, so
        # the JNI layer only has to wrap it. Needs HTTP for its model backends.
        list(APPEND WANYI_PORT_CHECK_OPTIONS WITH_ANDROID)
    endif()
    wanyi_add_port_library(wanyi_port_check ${WANYI_PORT_CHECK_OPTIONS})
    if(AGENT_BUILD_TESTS)
        add_executable(port_wiring_tests tests/port_wiring_tests.cpp)
        target_link_libraries(port_wiring_tests PRIVATE wanyi_port_check)
        add_test(NAME port_wiring_tests COMMAND port_wiring_tests)
        if("WITH_ANDROID" IN_LIST WANYI_PORT_CHECK_OPTIONS)
            add_executable(android_facade_tests tests/android_facade_tests.cpp)
            target_link_libraries(android_facade_tests PRIVATE wanyi_port_check)
            add_test(NAME android_facade_tests COMMAND android_facade_tests)
        endif()
    endif()
endif()

# Host check of the iOS bridge (ios/): the Objective-C++ AGTAgent facade and
# the NSURLSession Claude engine, built and run on macOS.
if(AGENT_BUILD_TESTS AND APPLE AND TARGET agent_sqlite)
    enable_language(OBJCXX)
    add_executable(apple_bridge_tests
        ios/Tests/bridge_tests.mm
        ios/AgentBridge/AGTAgent.mm
        ios/AgentBridge/AGTPhoneSensors.mm
        ios/AgentBridge/AGTPhoneLookup.mm
        ios/AgentBridge/AGTPhoneMaps.mm
        platform/apple/apple_claude_inference.mm
        platform/apple/apple_model_router.mm
        platform/apple/apple_messages_client.mm
        platform/apple/apple_openai_inference.mm
    )
    target_include_directories(apple_bridge_tests PRIVATE ios/AgentBridge platform/apple)
    target_compile_options(apple_bridge_tests PRIVATE -fobjc-arc)
    target_link_libraries(apple_bridge_tests PRIVATE
        agent_link agent_linux agent_sqlite ${AGENT_SQLITE_TARGET} "-framework Foundation")
    add_test(NAME apple_bridge_tests COMMAND apple_bridge_tests)
endif()
