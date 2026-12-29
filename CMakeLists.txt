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
# Install the glasses app SDK (headers + libglasses_ui + a CMake package) so a
# third party can find_package(glasses_sdk) and build an app plugin against it
# (docs/glasses-sim.md §4b). On by default with the demo/tests, since the SDK is
# the glasses_ui library they build anyway.
option(AGENT_INSTALL_SDK "Install the glasses app SDK (headers, libglasses_ui, CMake package)" ON)

add_library(agent_core
    src/agent_core.cpp
    src/basic_rules.cpp
    src/capability.cpp
    src/compressor_chain.cpp
    src/realtime_bridge.cpp
    src/task_stack.cpp
    src/tool_selector.cpp
    src/long_term_memory.cpp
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

# Capability-boundary prompt text for host adapters (std::string, not a core
# value type). Built from the same Capability lists as the catalog and policy.
add_library(agent_prompt platform/prompt/boundary_prompt.cpp)
target_include_directories(agent_prompt PUBLIC platform/prompt)
target_link_libraries(agent_prompt PUBLIC agent_core)
target_compile_features(agent_prompt PUBLIC cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(agent_prompt PRIVATE -Wall -Wextra -Wpedantic)
endif()

# The minimal JSON reader/writer (mini_json): a standalone, dependency-free
# translation unit. It used to live inside agent_llm, which drags in agent_core;
# the glasses UI library and the app SDK need only this, so it is its own
# target. agent_llm and everyone else that uses JSON links agent_json.
add_library(agent_json platform/claude/mini_json.cpp)
target_include_directories(agent_json PUBLIC platform/claude)
target_compile_features(agent_json PUBLIC cxx_std_17)
# PIC so it can be linked into the shared glasses_ui (and any shared plugin).
set_target_properties(agent_json PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(agent_json PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Model API mappings without a transport: Claude Messages and the
# OpenAI-compatible Chat Completions dialect (DeepSeek, Qwen, Kimi, GLM,
# Ollama, ...). Apple platforms send them over NSURLSession, Linux over curl.
add_library(agent_llm
    platform/claude/claude_messages.cpp
    platform/claude/claude_router.cpp
    platform/openai/openai_chat.cpp
)
target_include_directories(agent_llm PUBLIC platform/claude platform/openai)
target_link_libraries(agent_llm PUBLIC agent_core agent_json)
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
    platform/link/phone_apps.cpp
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
target_link_libraries(agent_link PUBLIC agent_llm agent_prompt Threads::Threads)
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

# The maps mock (platform/link/mock_map.cpp): a deterministic IMapProvider and
# GPS walker for the host, like platform/linux/realtime_loopback. A verification
# adapter, not a product path: it stays out of agent_link (which the phone-side
# port libraries link) and is built only for the demo and the tests.
if(AGENT_BUILD_LINUX_DEMO OR AGENT_BUILD_TESTS)
    add_library(agent_link_mock platform/link/mock_map.cpp)
    target_include_directories(agent_link_mock PUBLIC platform/link)
    target_link_libraries(agent_link_mock PUBLIC agent_link)
    target_compile_features(agent_link_mock PUBLIC cxx_std_17)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(agent_link_mock PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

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

    # The host agent (app/host_agent.cpp): the SoC-style core run on the Linux
    # desktop, with a larger capability list, skills, Claude/OpenAI-compatible
    # model backends configured from the user's settings, and SQLite
    # persistence. It is compiled as its own "wide" runtime: the same sources as
    # the core/adapters, built with larger fixed capacities (Text 2 KiB,
    # MemoryText 4 KiB, ToolArgs 8 KiB, catalog 40) so skill documents and
    # desktop replies are not clipped at the glasses' 191 bytes. The default
    # build of agent_core/agent_linux stays at the glasses capacities.
    set(WANYI_HOST_WIDE_SOURCES
        src/agent_core.cpp
        src/basic_rules.cpp
        src/capability.cpp
        src/compressor_chain.cpp
        src/realtime_bridge.cpp
        src/task_stack.cpp
        src/tool_selector.cpp
        src/long_term_memory.cpp
        platform/linux/linux_adapters.cpp
        platform/linux/realtime_loopback.cpp
        platform/prompt/boundary_prompt.cpp
        platform/claude/claude_messages.cpp
        platform/claude/claude_router.cpp
        platform/claude/mini_json.cpp
        platform/openai/openai_chat.cpp
        platform/host/host_capabilities.cpp
        platform/host/host_tools.cpp
        platform/host/claude_settings.cpp
        platform/host/skill.cpp
        platform/host/plugin.cpp
        platform/host/guard.cpp
        platform/host/markdown_memory_io.cpp
        platform/host/hooks.cpp
        platform/host/app_knowledge.cpp
        platform/host/os_primitives.cpp
    )
    set(WANYI_HOST_WIDE_INCLUDES
        include platform/linux platform/prompt platform/claude platform/openai platform/host
    )
    if(TARGET agent_http)
        list(APPEND WANYI_HOST_WIDE_SOURCES
            platform/http/http_client.cpp
            platform/http/http_router.cpp
            platform/claude/claude_inference.cpp
            platform/openai/openai_inference.cpp
        )
        list(APPEND WANYI_HOST_WIDE_INCLUDES platform/http)
    endif()
    if(TARGET agent_sqlite)
        list(APPEND WANYI_HOST_WIDE_SOURCES platform/sqlite/sqlite_store.cpp)
        list(APPEND WANYI_HOST_WIDE_INCLUDES platform/sqlite)
    endif()
    add_library(wanyi_host_runtime STATIC ${WANYI_HOST_WIDE_SOURCES})
    target_include_directories(wanyi_host_runtime PUBLIC ${WANYI_HOST_WIDE_INCLUDES})
    target_compile_features(wanyi_host_runtime PUBLIC cxx_std_17)
    target_compile_definitions(wanyi_host_runtime PUBLIC
        AGENT_TEXT_CAPACITY=2048
        AGENT_MEMORY_CONTEXT_CAPACITY=4096
        AGENT_TASK_TITLE_CAPACITY=128
        AGENT_TASK_SUMMARY_CAPACITY=1024
        AGENT_TOOL_ARGS_CAPACITY=8192
        AGENT_TOOL_CATALOG_CAPACITY=40
        AGENT_TOOL_STEP_CAPACITY=12
    )
    if(TARGET agent_http)
        target_link_libraries(wanyi_host_runtime PUBLIC CURL::libcurl)
        target_compile_definitions(wanyi_host_runtime PUBLIC AGENT_HOST_HAVE_CURL=1)
    endif()
    if(TARGET agent_sqlite)
        target_link_libraries(wanyi_host_runtime PUBLIC ${AGENT_SQLITE_TARGET})
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(wanyi_host_runtime PUBLIC Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(wanyi_host_runtime PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    # Ship the IMAP/SMTP mail helper beside the host binary so the messaging
    # tool can find it without a source checkout; tests point WANYI_MAIL_SCRIPT
    # at the source copy.
    configure_file(platform/host/mail_imap.py
        ${CMAKE_CURRENT_BINARY_DIR}/mail_imap.py COPYONLY)
    # The UI inspection helper (accessibility tree + OCR/rectangle fallback)
    # ships the same way.
    configure_file(platform/host/ui_inspect.py
        ${CMAKE_CURRENT_BINARY_DIR}/ui_inspect.py COPYONLY)
    # The Chrome/CDP automation helper for the `browser` tool.
    configure_file(platform/host/browser_cdp.py
        ${CMAKE_CURRENT_BINARY_DIR}/browser_cdp.py COPYONLY)
    # The local small-model ASR helper for `/voice` input.
    configure_file(platform/host/asr.py
        ${CMAKE_CURRENT_BINARY_DIR}/asr.py COPYONLY)
    # The local small-model TTS helper for `/tts` spoken replies.
    configure_file(platform/host/tts.py
        ${CMAKE_CURRENT_BINARY_DIR}/tts.py COPYONLY)
    target_compile_definitions(wanyi_host_runtime PUBLIC
        WANYI_HOST_MAIL_SCRIPT_PATH="${CMAKE_CURRENT_BINARY_DIR}/mail_imap.py"
        WANYI_HOST_UI_SCRIPT_PATH="${CMAKE_CURRENT_BINARY_DIR}/ui_inspect.py"
        WANYI_HOST_BROWSER_SCRIPT_PATH="${CMAKE_CURRENT_BINARY_DIR}/browser_cdp.py"
        WANYI_HOST_ASR_SCRIPT_PATH="${CMAKE_CURRENT_BINARY_DIR}/asr.py"
        WANYI_HOST_TTS_SCRIPT_PATH="${CMAKE_CURRENT_BINARY_DIR}/tts.py")

    add_executable(wanyi_host_agent app/host_agent.cpp)
    target_link_libraries(wanyi_host_agent PRIVATE wanyi_host_runtime)
    if(TARGET agent_claude)
        target_compile_definitions(wanyi_host_agent PRIVATE AGENT_HAVE_CLAUDE=1)
    endif()
    if(TARGET agent_http)
        target_compile_definitions(wanyi_host_agent PRIVATE AGENT_HAVE_HTTP=1)
    endif()
    if(TARGET agent_sqlite)
        target_compile_definitions(wanyi_host_agent PRIVATE AGENT_HAVE_SQLITE=1)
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

# The glasses UI framework (docs/ui-boundaries.md): what to draw (widgets,
# cards, layers, templates, the layout engine, the vector map, captions, the
# run screen) and how a frame reaches a panel (IPanel). It depends on nothing
# but the standard library, the link's message types (nav_link / workout_link)
# and mini_json -- not on the agent core, the MCU/SoC nodes or the rest of the
# simulator -- so it builds and links on its own. The host renderer
# (hud_raster.cpp, stb_truetype) and the reference panel driver
# (microled_panel.cpp, MIPI DCS) are platform adapters that live here for now;
# a port swaps them (LVGL on an MCU) without touching the templates.
if(AGENT_BUILD_LINUX_DEMO OR AGENT_BUILD_TESTS)
    # SHARED so an app plugin (.so) can link it: the plugin calls the UI's
    # functions (ui::text, layout, the templates), and a shared library resolves
    # those against this one copy at load. The simulator links the same library.
    add_library(glasses_ui SHARED
        platform/glasses_ui/hud_ui.cpp
        platform/glasses_ui/card_frame.cpp
        platform/glasses_ui/hud_layout.cpp
        platform/glasses_ui/hud_map.cpp
        platform/glasses_ui/hud_caption.cpp
        platform/glasses_ui/hud_run.cpp
        platform/glasses_ui/hud_raster.cpp
        platform/glasses_ui/microled_panel.cpp
    )
    # The UI's own headers; sim/glasses for sim_types.hpp (SimTime), which the
    # UI still borrows until it owns its clock type; the repo root so the host
    # renderer can reach sim/third_party/stb (stb_truetype.h). The PUBLIC
    # interface is export-safe: at build time the source dirs, at install time
    # the staged SDK include dir (the package config points there), so the
    # exported target carries no absolute build paths.
    target_include_directories(glasses_ui PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/platform/glasses_ui>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sim/glasses>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:include>)
    # The UI needs only the JSON writer (agent_json) and the link's message
    # types (nav_link.hpp / workout_link.hpp, header-only; pace_text/speed_text
    # are inline in workout_link.hpp). It does NOT link agent_link or agent_core.
    # agent_json is an implementation detail (the UI's .cpp use it for hud_json
    # and the panel config), so it is PRIVATE: the exported SDK package does not
    # have to carry it, and a plugin that does not touch JSON does not link it.
    target_link_libraries(glasses_ui PRIVATE agent_json)
    target_include_directories(glasses_ui PRIVATE platform/link)
    target_compile_features(glasses_ui PUBLIC cxx_std_17)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(glasses_ui PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    # --- The glasses app SDK package (docs/glasses-sim.md §4b) ---------------
    # A third party builds an app plugin (.so) against this: find_package(glasses_sdk)
    # gives the public headers and glasses_sdk::glasses_ui to link. The headers are
    # staged flat under <prefix>/include (glasses/ and agent/ keep their subdirs) so
    # the bare-name includes inside them resolve; the UI library is the shared lib
    # the plugin's UI calls resolve against at load.
    if(AGENT_INSTALL_SDK)
        include(GNUInstallDirs)
        include(CMakePackageConfigHelpers)

        # Stage the public headers. Everything a plugin may include, with the
        # subdirs the bare-name includes need (glasses/, agent/) and the rest flat.
        set(GLASSES_SDK_HEADERS
            include/glasses/app.hpp
            include/glasses/plugin.hpp
            include/agent/types.hpp
            include/agent/fixed_text.hpp
            sim/glasses/app_api.hpp
            sim/glasses/vlm_prompts.hpp
            sim/glasses/vision_policy.hpp
            sim/glasses/app_ipc.hpp
            sim/glasses/app_client.hpp
            sim/glasses/app_permissions.hpp
            sim/glasses/sensors.hpp
            sim/glasses/sim_types.hpp
            platform/glasses_ui/hud_ui.hpp
            platform/glasses_ui/card_frame.hpp
            platform/glasses_ui/hud_layout.hpp
            platform/glasses_ui/hud_map.hpp
            platform/glasses_ui/hud_caption.hpp
            platform/glasses_ui/hud_run.hpp
            platform/glasses_ui/hud_raster.hpp
            platform/glasses_ui/microled_panel.hpp
            platform/link/nav_link.hpp
            platform/link/workout_link.hpp
        )
        foreach(h ${GLASSES_SDK_HEADERS})
            get_filename_component(_dir "${h}" DIRECTORY)
            get_filename_component(_name "${h}" NAME)
            # glasses/ and agent/ keep their subdir under include/; the rest go
            # flat under include/. (_dir is like "include/glasses", so strip the
            # leading "include/" to get the subdir relative to the install include
            # dir -- otherwise it would double up to include/include/.)
            if(_dir MATCHES "^include/(glasses|agent)$")
                string(REGEX REPLACE "^include/" "" _sub "${_dir}")
                install(FILES "${h}" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/${_sub}")
            else()
                install(FILES "${h}" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
            endif()
        endforeach()

        # The UI library, exported as glasses_sdk::glasses_ui.
        install(TARGETS glasses_ui
            EXPORT glasses_sdk-targets
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
        install(EXPORT glasses_sdk-targets
            FILE glasses_sdkTargets.cmake
            NAMESPACE glasses_sdk::
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/glasses_sdk")

        # The package config: find_package(glasses_sdk) loads this, which pulls in
        # the exported targets and points the include directory at the staged headers.
        write_basic_package_version_file(
            "${CMAKE_CURRENT_BINARY_DIR}/glasses_sdkConfigVersion.cmake"
            VERSION ${PROJECT_VERSION}
            COMPATIBILITY SameMajorVersion)
        configure_package_config_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/glasses_sdkConfig.cmake.in"
            "${CMAKE_CURRENT_BINARY_DIR}/glasses_sdkConfig.cmake"
            INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/glasses_sdk")
        install(FILES
            "${CMAKE_CURRENT_BINARY_DIR}/glasses_sdkConfig.cmake"
            "${CMAKE_CURRENT_BINARY_DIR}/glasses_sdkConfigVersion.cmake"
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/glasses_sdk")
    endif()
endif()

# AI glasses simulator (docs/glasses-sim.md): MCU + SoC + MIPI camera, the
# app API and sample apps; the phone link and cloud models as backends.
if(AGENT_BUILD_LINUX_DEMO OR AGENT_BUILD_TESTS)
    add_library(glasses_sim
        sim/glasses/actions.cpp
        sim/glasses/app_host.cpp
        sim/glasses/app_network.cpp
        sim/glasses/app_permissions.cpp
        sim/glasses/app_process.cpp
        sim/glasses/archery_assets.cpp
        sim/glasses/archery_game.cpp
        sim/glasses/camera.cpp
        sim/glasses/devices.cpp
        sim/glasses/frame_source.cpp
        sim/glasses/glasses_simulator.cpp
        sim/glasses/imu.cpp
        sim/glasses/ipc.cpp
        sim/glasses/jpeg.cpp
        sim/glasses/llama_server.cpp
        sim/glasses/location_replay.cpp
        sim/glasses/mcu_node.cpp
        sim/glasses/notify_center.cpp
        sim/glasses/models.cpp
        sim/glasses/navigation_replay.cpp
        sim/glasses/ocr.cpp
        sim/glasses/person_detector.cpp
        sim/glasses/phone_maps_sim.cpp
        sim/glasses/phone_sim.cpp
        sim/glasses/plugin_loader.cpp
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
    # The process boundary's halves (docs/app-host.md §5, §12 step 2):
    #
    #   glasses_app_ipc     the wire format and the channel/ring (app_ipc.*),
    #                       shared by both ends. Small and vector<string>-free
    #                       at the interface, so a plugin can link it.
    #   glasses_app_client  the runtime inside an app's process
    #                       (app_client.*). An app binary links this and the
    #                       UI, NOT the simulator -- that is the point.
    #   app_process.cpp     the host's half; it lives in glasses_sim because it
    #                       serves the host's devices.
    add_library(glasses_app_ipc STATIC
        sim/glasses/app_ipc.cpp
        # sim_types.cpp travels with the wire: the app's process names its
        # labels and trigger reasons in the ready message, and it must be able
        # to do that without linking the simulator.
        sim/glasses/sim_types.cpp
    )
    target_link_libraries(glasses_app_ipc PUBLIC agent_json)
    target_include_directories(glasses_app_ipc PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sim/glasses>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/platform/glasses_ui>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/platform/claude>
        $<INSTALL_INTERFACE:include>)
    target_compile_features(glasses_app_ipc PUBLIC cxx_std_17)

    add_library(glasses_app_client STATIC sim/glasses/app_client.cpp)
    target_link_libraries(glasses_app_client PUBLIC glasses_app_ipc glasses_ui)
    target_include_directories(glasses_app_client PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/sim/glasses>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/agent>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/platform/link>
        $<INSTALL_INTERFACE:include>)
    target_compile_features(glasses_app_client PUBLIC cxx_std_17)
    set_target_properties(glasses_app_ipc glasses_app_client PROPERTIES
        POSITION_INDEPENDENT_CODE ON)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(t glasses_app_ipc glasses_app_client)
            target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
        endforeach()
    endif()
    target_link_libraries(glasses_sim PUBLIC glasses_app_ipc)
    target_include_directories(glasses_sim PUBLIC sim/glasses)
    # The viewer's JPEG encoder is hot; keep it usable in Debug/ASan builds.
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(sim/glasses/jpeg.cpp PROPERTIES COMPILE_OPTIONS "-O2")
    endif()
    target_link_libraries(glasses_sim PUBLIC glasses_ui agent_link agent_link_mock agent_linux)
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
    add_executable(wanyi_device_sim app/device_sim.cpp)
    target_link_libraries(wanyi_device_sim PRIVATE agent_device_sim)

    add_executable(wanyi_glasses_sim app/glasses_sim.cpp)
    target_link_libraries(wanyi_glasses_sim PRIVATE glasses_sim)

    # The archery game's sprite bake (sim/tools/bake_sprite.cpp): a stand-alone
    # offline tool, not part of the simulator's build or its link. Run it by hand
    # when the model or its texture changes, then commit the generated
    # sim/glasses/archery_assets.{hpp,cpp}:
    #   cmake --build build --target bake_archery_sprite
    #   ./build/bake_archery_sprite --out sim/glasses [--preview DIR]
    add_executable(bake_archery_sprite sim/tools/bake_sprite.cpp)
    target_link_libraries(bake_archery_sprite PRIVATE Threads::Threads)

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

# Layer 2 device-side simulation (docs/device-sim.md): the minimal MCU
# firmware loop and SoC Linux software loop on the real IPC frame wire.
if(AGENT_BUILD_LINUX_DEMO OR AGENT_BUILD_TESTS)
    add_library(agent_device_sim
        sim/device/device_link.cpp
        sim/device/device_mcu.cpp
        sim/device/device_soc.cpp
        sim/device/device_node.cpp
        sim/glasses/ipc.cpp
        sim/glasses/sim_types.cpp
    )
    target_include_directories(agent_device_sim PUBLIC
        sim/device
        sim/glasses
    )
    target_link_libraries(agent_device_sim PUBLIC agent_core agent_linux)
    # The phone-side device service and the SoC link client need the real
    # encrypted link (platform/link); when the link is available they join the
    # same library so a device build with the phone service links it.
    if(TARGET agent_link AND (APPLE OR UNIX))
        target_sources(agent_device_sim PRIVATE sim/device/device_phone.cpp)
        target_link_libraries(agent_device_sim PUBLIC agent_link)
        target_compile_definitions(agent_device_sim PUBLIC AGENT_DEVICE_HAVE_LINK=1)
    endif()
    target_compile_features(agent_device_sim PUBLIC cxx_std_17)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(agent_device_sim PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(AGENT_BUILD_TESTS)
    enable_testing()
    add_executable(device_sim_tests tests/device_sim_tests.cpp)
    target_link_libraries(device_sim_tests PRIVATE agent_device_sim)
    add_test(NAME device_sim_tests COMMAND device_sim_tests)

    add_executable(agent_core_tests tests/core_tests.cpp)
    target_link_libraries(agent_core_tests PRIVATE agent_linux)
    add_test(NAME agent_core_tests COMMAND agent_core_tests)

    add_executable(agent_core_unit_tests tests/agent_core_unit_tests.cpp)
    target_link_libraries(agent_core_unit_tests PRIVATE agent_linux)
    add_test(NAME agent_core_unit_tests COMMAND agent_core_unit_tests)

    add_executable(openai_chat_tests tests/openai_chat_tests.cpp)
    target_link_libraries(openai_chat_tests PRIVATE agent_llm)
    add_test(NAME openai_chat_tests COMMAND openai_chat_tests)

    add_executable(glasses_sim_tests tests/glasses_sim_tests.cpp)
    target_link_libraries(glasses_sim_tests PRIVATE glasses_sim)
    target_compile_definitions(glasses_sim_tests PRIVATE AGENT_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME glasses_sim_tests COMMAND glasses_sim_tests)

    # A minimal app plugin the loader test dlopen's (tests/test_plugin.cpp): it
    # proves the SDK header -> plugin .so -> host loader -> running SocApp chain.
    # Built next to the test so the test can find it by a known path.
    if(UNIX AND NOT APPLE)
        add_library(test_plugin SHARED tests/test_plugin.cpp)
        target_link_libraries(test_plugin PRIVATE glasses_ui)
        target_include_directories(test_plugin PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/sim/glasses ${CMAKE_SOURCE_DIR}/platform/glasses_ui ${CMAKE_SOURCE_DIR}/platform/link ${CMAKE_SOURCE_DIR}/include/agent)
        add_dependencies(glasses_sim_tests test_plugin)
        # A process-mode app (tests/test_process_app.cpp): a program linked
        # against the app side only -- the client runtime, the UI, and nothing
        # of the simulator. If this link ever needed glasses_sim, the process
        # boundary would be a fiction.
        add_executable(test_process_app tests/test_process_app.cpp)
        target_link_libraries(test_process_app PRIVATE glasses_app_client)
        # Both binaries in one directory, so the test finds the app by the same
        # known-path rule it uses for test_plugin.
        set_target_properties(test_process_app PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
        add_dependencies(glasses_sim_tests test_process_app)
        set_property(TARGET glasses_sim_tests PROPERTY
            ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:glasses_ui>")
        # The app binary's UI is the same shared library, found the same way.
        set_property(TARGET test_process_app APPEND PROPERTY
            BUILD_RPATH "$<TARGET_FILE_DIR:glasses_ui>")
    endif()

    if(APPLE OR UNIX)
        add_executable(link_tests tests/link_tests.cpp)
        target_link_libraries(link_tests PRIVATE agent_link agent_link_mock agent_linux)
        add_test(NAME link_tests COMMAND link_tests)
    endif()

    if(TARGET agent_sqlite AND (APPLE OR UNIX))
        add_executable(sqlite_store_tests tests/sqlite_store_tests.cpp)
        target_link_libraries(sqlite_store_tests PRIVATE
            agent_sqlite agent_linux ${AGENT_SQLITE_TARGET})
        add_test(NAME sqlite_store_tests COMMAND sqlite_store_tests)
    endif()

    if(TARGET wanyi_host_runtime)
        add_executable(host_agent_tests tests/host_agent_tests.cpp)
        target_link_libraries(host_agent_tests PRIVATE wanyi_host_runtime)
        target_compile_definitions(host_agent_tests PRIVATE AGENT_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
        add_test(NAME host_agent_tests COMMAND host_agent_tests)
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
