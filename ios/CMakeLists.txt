# iOS client for the portable agent core. Generates an Xcode project:
#
#   cmake --preset ios-sim && cmake --build --preset ios-sim   # simulator
#   cmake --preset ios                                          # device project
#
# Simulator and device use separate build trees: CMake bakes the configured
# SDK's Swift runtime directory into the project's link paths, so one
# project cannot link for both.
#
# The core and its portable adapters are compiled from the parent tree, so
# the app always builds against the same sources as the Linux tests.
cmake_minimum_required(VERSION 3.21)
project(WanyiAgent VERSION 0.1.0 LANGUAGES C CXX OBJC OBJCXX Swift)

if(NOT CMAKE_GENERATOR STREQUAL "Xcode" OR NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    message(FATAL_ERROR "Configure with -G Xcode -DCMAKE_SYSTEM_NAME=iOS (see CMakePresets.json)")
endif()

set(AGENT_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(AGENT_BUNDLE_ID "com.example.wanyi.agent" CACHE STRING "App bundle identifier")
set(AGENT_DEVELOPMENT_TEAM "" CACHE STRING "Apple development team ID (device builds)")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 17)

# Core, portable verification adapters, SQLite store, Claude message mapping
# and the Apple (NSURLSession) transport, plus the Objective-C++ bridge.
add_library(agent_ios STATIC
    ${AGENT_ROOT}/src/agent_core.cpp
    ${AGENT_ROOT}/src/basic_rules.cpp
    ${AGENT_ROOT}/src/capability.cpp
    ${AGENT_ROOT}/src/compressor_chain.cpp
    ${AGENT_ROOT}/src/realtime_bridge.cpp
    ${AGENT_ROOT}/src/task_stack.cpp
    ${AGENT_ROOT}/src/tool_selector.cpp
    ${AGENT_ROOT}/platform/linux/linux_adapters.cpp
    ${AGENT_ROOT}/platform/sqlite/sqlite_store.cpp
    ${AGENT_ROOT}/platform/claude/claude_messages.cpp
    ${AGENT_ROOT}/platform/claude/claude_router.cpp
    ${AGENT_ROOT}/platform/claude/mini_json.cpp
    ${AGENT_ROOT}/platform/openai/openai_chat.cpp
    ${AGENT_ROOT}/platform/link/link_codec.cpp
    ${AGENT_ROOT}/platform/link/link_crypto.cpp
    ${AGENT_ROOT}/platform/link/link_discovery.cpp
    ${AGENT_ROOT}/platform/link/link_endpoint.cpp
    ${AGENT_ROOT}/platform/link/link_noise.cpp
    ${AGENT_ROOT}/platform/link/link_rpc.cpp
    ${AGENT_ROOT}/platform/link/pairing_store.cpp
    ${AGENT_ROOT}/platform/link/phone_context.cpp
    ${AGENT_ROOT}/platform/link/phone_lookup.cpp
    ${AGENT_ROOT}/platform/link/phone_apps.cpp
    ${AGENT_ROOT}/platform/link/ancs.cpp
    ${AGENT_ROOT}/platform/link/ancs_session.cpp
    ${AGENT_ROOT}/platform/link/notify_filter.cpp
    ${AGENT_ROOT}/platform/link/nav_link.cpp
    ${AGENT_ROOT}/platform/link/map_service.cpp
    ${AGENT_ROOT}/platform/link/workout_link.cpp
    ${AGENT_ROOT}/platform/link/capabilities.cpp
    ${AGENT_ROOT}/platform/link/third_party/monocypher/monocypher.c
    ${AGENT_ROOT}/platform/apple/apple_claude_inference.mm
    ${AGENT_ROOT}/platform/apple/apple_model_router.mm
    ${AGENT_ROOT}/platform/apple/apple_messages_client.mm
    ${AGENT_ROOT}/platform/apple/apple_openai_inference.mm
    AgentBridge/AGTAgent.mm
    AgentBridge/AGTPhoneSensors.mm
    AgentBridge/AGTPhoneLookup.mm
    AgentBridge/AGTPhoneApps.mm
    AgentBridge/AGTPhoneMaps.mm
)
target_include_directories(agent_ios PUBLIC
    ${AGENT_ROOT}/include
    ${AGENT_ROOT}/platform/linux
    ${AGENT_ROOT}/platform/sqlite
    ${AGENT_ROOT}/platform/claude
    ${AGENT_ROOT}/platform/openai
    ${AGENT_ROOT}/platform/link
    ${AGENT_ROOT}/platform/link/third_party/monocypher
    ${AGENT_ROOT}/platform/apple
    AgentBridge
)
set_target_properties(agent_ios PROPERTIES
    XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES
    XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET 17.0
    # Keep the library out of archives, or Xcode makes a generic archive
    # instead of an iOS app archive that App Store Connect accepts.
    XCODE_ATTRIBUTE_SKIP_INSTALL YES
)
target_compile_options(agent_ios PRIVATE -Wall -Wextra)

set(APP_SOURCES
    App/WanyiApp.swift
    App/AgentSession.swift
    App/AgentSettings.swift
    App/ChatView.swift
    App/TasksView.swift
    App/SettingsView.swift
    App/GlassesSettingsView.swift
    App/NotifySettings.swift
    App/SensorSettingsView.swift
    App/SensorTriggers.swift
    App/Speech.swift
    App/Voice.swift
    App/VoiceCallView.swift
    App/ImageAttachment.swift
    App/Workout.swift
    App/RunSettingsView.swift
)
set(APP_RESOURCES
    Resources/Assets.xcassets
    Resources/PrivacyInfo.xcprivacy
)
add_executable(WanyiAgent MACOSX_BUNDLE ${APP_SOURCES} ${APP_RESOURCES})
set_source_files_properties(${APP_RESOURCES} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
target_link_libraries(WanyiAgent PRIVATE
    agent_ios
    sqlite3
    "-framework Foundation"
    "-framework UIKit"
    "-framework SwiftUI"
    "-framework Security"
    "-framework AVFoundation"
    "-framework Speech"
    "-framework CoreLocation"
    "-framework CoreMotion"
    "-framework MapKit"
    "-framework EventKit"
    "-framework Contacts"
    "-framework Network"
    "-framework HealthKit"
    "-framework MediaPlayer"
    "-framework CoreBluetooth"
)
set_target_properties(WanyiAgent PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/Resources/Info.plist.in
    MACOSX_BUNDLE_GUI_IDENTIFIER ${AGENT_BUNDLE_ID}
    MACOSX_BUNDLE_BUNDLE_NAME WanyiAgent
    RESOURCE "${APP_RESOURCES}"
    # Info.plist reads these; archive.sh overrides the build number per upload.
    XCODE_ATTRIBUTE_MARKETING_VERSION ${PROJECT_VERSION}
    XCODE_ATTRIBUTE_CURRENT_PROJECT_VERSION 1
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER ${AGENT_BUNDLE_ID}
    XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET 17.0
    XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
    XCODE_ATTRIBUTE_SWIFT_VERSION 5.0
    XCODE_ATTRIBUTE_SWIFT_OBJC_BRIDGING_HEADER ${CMAKE_CURRENT_SOURCE_DIR}/App/Wanyi-Bridging-Header.h
    XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES
    XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
    # HealthKit (heart rate, saving runs); automatic signing adds the capability to the App ID.
    XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS ${CMAKE_CURRENT_SOURCE_DIR}/Resources/WanyiAgent.entitlements
    XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${AGENT_DEVELOPMENT_TEAM}"
    XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME AppIcon
    XCODE_ATTRIBUTE_SKIP_INSTALL NO
    XCODE_ATTRIBUTE_INSTALL_PATH "$(LOCAL_APPS_DIR)"
    XCODE_GENERATE_SCHEME YES
)
