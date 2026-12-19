# macOS backend of remotewm-host (ADR 0011 tier 1): see README.md (design, API map) and VERIFY.md (first run on a Mac).
#
# portable/  plain C++ (key mapping, window model, damage arithmetic, pointer model, catalogue model, statistics,
#            permissions, command line): built on every platform and unit-tested on Linux (remotewm_host_mac_tests).
# src/       Objective-C++ (AppKit, ApplicationServices/AX, CoreGraphics, ScreenCaptureKit, Carbon TIS,
#            UserNotifications, ServiceManagement): built only on APPLE into the bundle remotewm-host.app
#            (installed per user as ~/Applications/RemoteWM Host.app by `remotewm-host --install`).
add_library(remotewm_host_mac_portable STATIC
  portable/keymap.cpp portable/window_model.cpp portable/input_model.cpp portable/catalogue_model.cpp
  portable/host_model.cpp)
target_include_directories(remotewm_host_mac_portable PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/portable)
target_link_libraries(remotewm_host_mac_portable PUBLIC remotewm::seamless PRIVATE remotewm::build_flags)
remotewm_add_test(remotewm_host_mac_tests SOURCES tests/mac_portable_test.cpp tests/playback_test.cpp DEPS remotewm_host_mac_portable)

if(NOT APPLE)
  return()
endif()

# ---- RemoteWM Host.app (macOS 13+: SMAppService login items; ScreenCaptureKit is 12.3+) ---------------------------
if(CMAKE_OSX_DEPLOYMENT_TARGET AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 13.0)
  message(FATAL_ERROR "remotewm-host for macOS needs CMAKE_OSX_DEPLOYMENT_TARGET >= 13.0 (SMAppService)")
endif()
enable_language(OBJCXX)
if(TARGET remotewm_host_mac_tests)
  target_sources(remotewm_host_mac_tests PRIVATE tests/audio_samples_test.mm)
  target_include_directories(remotewm_host_mac_tests PRIVATE src)
  target_link_libraries(remotewm_host_mac_tests PRIVATE "-framework CoreMedia" "-framework CoreFoundation" "-framework Foundation")
endif()
set(REMOTEWM_MAC_BUNDLE_ID "org.remotewm.remotewm-host" CACHE STRING "CFBundleIdentifier of RemoteWM Host.app")
set(REMOTEWM_MAC_SIGN_IDENTITY "-" CACHE STRING
    "codesign identity for RemoteWM Host.app ('-' = ad-hoc; 'Developer ID Application: ...' for distribution)")

set(_mac_sources
  src/main.mm src/mac_backend.mm src/click_target.mm src/sck_capture.mm src/keyboard_layout.mm src/app_catalogue.mm src/status_ui.mm
  src/mac_util.mm src/sck_audio.mm)
set_source_files_properties(${_mac_sources} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
add_executable(remotewm-host MACOSX_BUNDLE ${_mac_sources})
target_include_directories(remotewm-host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(remotewm-host PRIVATE REMOTEWM_MAC_BUNDLE_ID="${REMOTEWM_MAC_BUNDLE_ID}")
target_link_libraries(remotewm-host PRIVATE remotewm::host_core remotewm_host_mac_portable remotewm_companion_state remotewm_companion_common
  "-framework AppKit" "-framework ApplicationServices" "-framework Carbon" "-framework CoreFoundation"
  "-framework CoreGraphics" "-framework CoreMedia" "-framework CoreVideo" "-framework Foundation"
  "-framework ScreenCaptureKit" "-framework ServiceManagement" "-framework SystemConfiguration"
  "-framework UserNotifications" "-framework Security"
  remotewm::build_flags)
set_target_properties(remotewm-host PROPERTIES
  OUTPUT_NAME remotewm-host
  MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/bundle/Info.plist.in
  MACOSX_BUNDLE_GUI_IDENTIFIER ${REMOTEWM_MAC_BUNDLE_ID}
  MACOSX_BUNDLE_BUNDLE_NAME "RemoteWM Host"
  MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
  MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
  MACOSX_BUNDLE_EXECUTABLE_NAME remotewm-host)

# Sign after every link: TCC (Screen Recording / Accessibility grants) is keyed to the code signature, and Apple
# Silicon refuses to run unsigned arm64 code. Ad-hoc ("-") works locally but a grant does not survive a rebuild;
# see VERIFY.md "Signing" for a stable self-signed identity and for Developer ID + notarisation.
add_custom_command(TARGET remotewm-host POST_BUILD
  COMMAND codesign --force --options runtime --timestamp=none
          --entitlements ${CMAKE_CURRENT_SOURCE_DIR}/bundle/remotewm-host.entitlements
          --sign "${REMOTEWM_MAC_SIGN_IDENTITY}" "$<TARGET_BUNDLE_DIR:remotewm-host>"
  VERBATIM)
