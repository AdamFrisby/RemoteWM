# macOS backend of rws-host (ADR 0011 tier 1): see README.md (design, API map) and VERIFY.md (first run on a Mac).
#
# portable/  plain C++ (key mapping, window model, damage arithmetic, pointer model, catalogue model, statistics,
#            permissions, command line): built on every platform and unit-tested on Linux (rws_host_mac_tests).
# src/       Objective-C++ (AppKit, ApplicationServices/AX, CoreGraphics, ScreenCaptureKit, Carbon TIS,
#            UserNotifications, ServiceManagement): built only on APPLE into the bundle rws-host.app
#            (installed per user as ~/Applications/RWS Host.app by `rws-host --install`).
add_library(rws_host_mac_portable STATIC
  portable/keymap.cpp portable/window_model.cpp portable/input_model.cpp portable/catalogue_model.cpp
  portable/host_model.cpp)
target_include_directories(rws_host_mac_portable PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/portable)
target_link_libraries(rws_host_mac_portable PUBLIC rws::seamless PRIVATE rws::build_flags)
rws_add_test(rws_host_mac_tests SOURCES tests/mac_portable_test.cpp DEPS rws_host_mac_portable)

if(NOT APPLE)
  return()
endif()

# ---- RWS Host.app (macOS 13+: SMAppService login items; ScreenCaptureKit is 12.3+) ---------------------------
if(CMAKE_OSX_DEPLOYMENT_TARGET AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 13.0)
  message(FATAL_ERROR "rws-host for macOS needs CMAKE_OSX_DEPLOYMENT_TARGET >= 13.0 (SMAppService)")
endif()
enable_language(OBJCXX)
set(RWS_MAC_BUNDLE_ID "org.remoteworkspaceshell.rws-host" CACHE STRING "CFBundleIdentifier of RWS Host.app")
set(RWS_MAC_SIGN_IDENTITY "-" CACHE STRING
    "codesign identity for RWS Host.app ('-' = ad-hoc; 'Developer ID Application: ...' for distribution)")

set(_mac_sources
  src/main.mm src/mac_backend.mm src/sck_capture.mm src/keyboard_layout.mm src/app_catalogue.mm src/status_ui.mm
  src/mac_util.mm)
set_source_files_properties(${_mac_sources} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
add_executable(rws-host MACOSX_BUNDLE ${_mac_sources})
target_include_directories(rws-host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(rws-host PRIVATE RWS_MAC_BUNDLE_ID="${RWS_MAC_BUNDLE_ID}")
target_link_libraries(rws-host PRIVATE rws::host_core rws_host_mac_portable rws_companion_state rws_companion_common
  "-framework AppKit" "-framework ApplicationServices" "-framework Carbon" "-framework CoreFoundation"
  "-framework CoreGraphics" "-framework CoreMedia" "-framework CoreVideo" "-framework Foundation"
  "-framework ScreenCaptureKit" "-framework ServiceManagement" "-framework SystemConfiguration"
  "-framework UserNotifications" "-framework Security"
  rws::build_flags)
set_target_properties(rws-host PROPERTIES
  OUTPUT_NAME rws-host
  MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/bundle/Info.plist.in
  MACOSX_BUNDLE_GUI_IDENTIFIER ${RWS_MAC_BUNDLE_ID}
  MACOSX_BUNDLE_BUNDLE_NAME "RWS Host"
  MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
  MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
  MACOSX_BUNDLE_EXECUTABLE_NAME rws-host)

# Sign after every link: TCC (Screen Recording / Accessibility grants) is keyed to the code signature, and Apple
# Silicon refuses to run unsigned arm64 code. Ad-hoc ("-") works locally but a grant does not survive a rebuild;
# see VERIFY.md "Signing" for a stable self-signed identity and for Developer ID + notarisation.
add_custom_command(TARGET rws-host POST_BUILD
  COMMAND codesign --force --options runtime --timestamp=none
          --entitlements ${CMAKE_CURRENT_SOURCE_DIR}/bundle/rws-host.entitlements
          --sign "${RWS_MAC_SIGN_IDENTITY}" "$<TARGET_BUNDLE_DIR:rws-host>"
  VERBATIM)
