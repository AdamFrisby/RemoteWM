find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick Network Widgets)
# Optional: session D-Bus (single instance, GlobalShortcuts portal for the global Leader, notifications, starting the
# remotewm-core user service). Without it those report "unavailable".
find_package(Qt6 QUIET COMPONENTS DBus)
set(CMAKE_AUTOMOC ON)
if(COMMAND qt_policy)
  qt_policy(SET QTP0001 NEW)
  if(Qt6_VERSION VERSION_GREATER_EQUAL 6.8)
    qt_policy(SET QTP0004 NEW)
  endif()
endif()

# ---- Optional Wayland capture component (keyboard-shortcuts-inhibit, pointer-constraints, relative-pointer) ----
# AUTO: built when wayland-client, wayland-scanner and Qt's QPA headers (Qt6::GuiPrivate) are all present.
# ON: required. OFF: never. Without it the shell reports these capabilities as unavailable on Wayland.
set(REMOTEWM_SHELL_WAYLAND "AUTO" CACHE STRING "Wayland capture component of remotewm-shell: AUTO, ON or OFF")
set_property(CACHE REMOTEWM_SHELL_WAYLAND PROPERTY STRINGS AUTO ON OFF)
set(REMOTEWM_SHELL_HAVE_WAYLAND 0)
set(remotewm_wayland_protocol_dir "${PROJECT_SOURCE_DIR}/third_party/wayland-protocols")
set(remotewm_wayland_protocols keyboard-shortcuts-inhibit-unstable-v1 pointer-constraints-unstable-v1 relative-pointer-unstable-v1)
if(NOT REMOTEWM_SHELL_WAYLAND STREQUAL "OFF")
  set(remotewm_wayland_missing)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(REMOTEWM_WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
    pkg_check_modules(REMOTEWM_WAYLAND_SERVER QUIET IMPORTED_TARGET wayland-server)  # tests only (mock compositor)
  endif()
  if(NOT REMOTEWM_WAYLAND_CLIENT_FOUND)
    list(APPEND remotewm_wayland_missing "wayland-client (pkg-config)")
  endif()
  find_program(REMOTEWM_WAYLAND_SCANNER wayland-scanner)
  if(NOT REMOTEWM_WAYLAND_SCANNER)
    list(APPEND remotewm_wayland_missing "wayland-scanner")
  endif()
  if(NOT TARGET Qt6::GuiPrivate)
    set(QT_NO_PRIVATE_MODULE_WARNING ON)  # only qpa/qplatformnativeinterface.h (the window's wl_surface) is used
    find_package(Qt6 QUIET COMPONENTS GuiPrivate)
  endif()
  if(NOT TARGET Qt6::GuiPrivate)
    list(APPEND remotewm_wayland_missing "Qt6::GuiPrivate (QPA native interface headers)")
  endif()
  foreach(proto IN LISTS remotewm_wayland_protocols)
    if(NOT EXISTS "${remotewm_wayland_protocol_dir}/${proto}.xml")
      list(APPEND remotewm_wayland_missing "${proto}.xml")
    endif()
  endforeach()
  if(NOT remotewm_wayland_missing)
    set(REMOTEWM_SHELL_HAVE_WAYLAND 1)
  elseif(REMOTEWM_SHELL_WAYLAND STREQUAL "ON")
    message(FATAL_ERROR "REMOTEWM_SHELL_WAYLAND=ON but missing: ${remotewm_wayland_missing}")
  else()
    message(STATUS "remotewm-shell: Wayland capture component disabled, missing: ${remotewm_wayland_missing}")
  endif()
endif()

# remotewm_wayland_generate(<out-var> <client|server>): protocol glue from the vendored XML (third_party/wayland-protocols).
function(remotewm_wayland_generate out_var side)
  set(gen_dir "${CMAKE_CURRENT_BINARY_DIR}/wayland-protocols")
  file(MAKE_DIRECTORY "${gen_dir}")
  set(outputs)
  foreach(proto IN LISTS remotewm_wayland_protocols)
    set(xml "${remotewm_wayland_protocol_dir}/${proto}.xml")
    set(header "${gen_dir}/${proto}-${side}-protocol.h")
    add_custom_command(OUTPUT "${header}"
      COMMAND "${REMOTEWM_WAYLAND_SCANNER}" ${side}-header "${xml}" "${header}"
      DEPENDS "${xml}" VERBATIM)
    list(APPEND outputs "${header}")
    if(side STREQUAL "client")  # the interface tables are shared by both sides; generate them once
      set(code "${gen_dir}/${proto}-protocol.c")
      add_custom_command(OUTPUT "${code}"
        COMMAND "${REMOTEWM_WAYLAND_SCANNER}" private-code "${xml}" "${code}"
        DEPENDS "${xml}" VERBATIM)
      list(APPEND outputs "${code}")
    endif()
  endforeach()
  set(${out_var} "${outputs}" PARENT_SCOPE)
endfunction()

if(REMOTEWM_SHELL_HAVE_WAYLAND)
  message(STATUS "remotewm-shell: Wayland capture component enabled (wayland-client ${REMOTEWM_WAYLAND_CLIENT_VERSION})")
  remotewm_wayland_generate(remotewm_wayland_client_glue client)
  # Qt-free protocol core; the Qt glue (platform/wayland_capture_backend.cpp) is part of remotewm_shell_logic.
  add_library(remotewm_shell_wayland STATIC ${remotewm_wayland_client_glue}
    src/platform/wayland_capture.cpp src/platform/wayland_capture.h)
  set_target_properties(remotewm_shell_wayland PROPERTIES AUTOMOC OFF)
  target_include_directories(remotewm_shell_wayland PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/wayland-protocols")
  target_link_libraries(remotewm_shell_wayland PUBLIC remotewm::base PkgConfig::REMOTEWM_WAYLAND_CLIENT PRIVATE remotewm::build_flags)
endif()

# UI-independent shell logic (testable without a scene graph).
if(NOT WIN32)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(REMOTEWM_SHELL_PULSE QUIET IMPORTED_TARGET libpulse)
  endif()
endif()
add_library(remotewm_shell_logic STATIC
  src/agent_server.cpp src/agent_server.h
  src/variant_list_model.cpp src/variant_list_model.h
  src/fuzzy.cpp src/fuzzy.h
  src/qt_input.cpp src/qt_input.h
  src/platform/native_capture.cpp src/platform/native_capture.h
  src/shell_settings.cpp src/shell_settings.h
  src/shell_backend.cpp src/shell_backend.h
  src/demo_backend.cpp src/demo_backend.h src/demo_desktop.cpp
  src/desktop_controller.cpp src/desktop_controller.h
  src/core_backend.cpp src/core_backend.h src/core_backend_transfers.cpp
  src/transfer_controller.cpp src/transfer_controller.h
  src/workspace_controller.cpp src/workspace_controller.h
  src/shell_controller.cpp src/shell_controller.h
  src/window_manager.cpp src/window_manager.h
  src/onboarding.cpp src/onboarding.h
  src/problem_report.cpp src/problem_report.h
  src/platform/microphone.cpp src/platform/microphone.h
  src/platform/open_with_registration.cpp
  src/platform/open_with.cpp src/platform/open_with.h
  src/platform/app_shortcut.cpp src/platform/app_shortcut.h
  src/platform/desktop_integration.cpp src/platform/desktop_integration.h
  src/platform/tray_icon.cpp src/platform/tray_icon.h)
target_include_directories(remotewm_shell_logic PUBLIC src)
target_link_libraries(remotewm_shell_logic PUBLIC remotewm::base remotewm::render remotewm::proto remotewm::ipc remotewm::input remotewm::layout remotewm::desktop Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::Network Qt6::Widgets PRIVATE remotewm::build_flags)
if(WIN32)
  # Windows capture backend (ADR 0016): low-level keyboard hook, ClipCursor, Raw Input.
  target_sources(remotewm_shell_logic PRIVATE src/platform/windows_capture.cpp)
  target_link_libraries(remotewm_shell_logic PRIVATE user32 ole32 uuid winmm shell32 advapi32)
elseif(TARGET PkgConfig::REMOTEWM_SHELL_PULSE)
  target_link_libraries(remotewm_shell_logic PRIVATE PkgConfig::REMOTEWM_SHELL_PULSE)
  target_compile_definitions(remotewm_shell_logic PRIVATE REMOTEWM_SHELL_HAVE_PULSE=1)
endif()
if(TARGET Qt6::DBus AND NOT WIN32)  # no session bus on Windows
  target_link_libraries(remotewm_shell_logic PRIVATE Qt6::DBus)
  target_compile_definitions(remotewm_shell_logic PRIVATE REMOTEWM_SHELL_HAVE_DBUS=1)
else()
  target_compile_definitions(remotewm_shell_logic PRIVATE REMOTEWM_SHELL_HAVE_DBUS=0)
  message(STATUS "remotewm-shell: Qt6DBus not found: no global Leader, single instance or desktop notifications")
endif()

set(REMOTEWM_SHELL_QML
  Theme.qml AgentBadge.qml DisplayWindow.qml SeamlessHost.qml Tile.qml StateOverlay.qml Chip.qml Hatch.qml TopRail.qml OverviewView.qml CommandPalette.qml
  LeaderHud.qml ZoneEditor.qml InspectorPanel.qml ShieldCurtain.qml Toasts.qml AddEndpointDialog.qml
  WorkspaceSwitcher.qml SeamlessWindow.qml SeamlessDock.qml PillButton.qml Field.qml InputComposition.qml KeyCap.qml
  IdentityDialog.qml EnrolDialog.qml OnboardingDialog.qml ReportDialog.qml
  TransferGlyph.qml TransferDropZone.qml LandingMarker.qml TransferBadge.qml TransferRow.qml TransfersTray.qml TransferConfirmDialog.qml)
set(qml_paths)
foreach(f IN LISTS REMOTEWM_SHELL_QML)
  set_source_files_properties(qml/${f} PROPERTIES QT_RESOURCE_ALIAS ${f})
  list(APPEND qml_paths qml/${f})
endforeach()
set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# Desktop mode surface (stream "desktop-wm", ADR 0010): qml/desktop/*.qml, aliased flat like the rest of RemoteWM.Shell.
set(REMOTEWM_SHELL_DESKTOP_QML
  DesktopWindow.qml DesktopSettings.qml PerformanceOverlay.qml WindowFrame.qml WindowThumbnail.qml AppIcon.qml AltTabSwitcher.qml DesktopOverview.qml
  FallbackTaskbar.qml WindowMenu.qml)
foreach(f IN LISTS REMOTEWM_SHELL_DESKTOP_QML)
  set_source_files_properties(qml/desktop/${f} PROPERTIES QT_RESOURCE_ALIAS ${f})
  list(APPEND qml_paths qml/desktop/${f})
endforeach()
include(qml/desktop/panel/panel.cmake)  # desktop-mode task bar and launcher (appends to qml_paths)
# The QML module is a static library so the executable and the multi-window test share the real windows.
qt_add_qml_module(remotewm_shell_qml STATIC URI RemoteWM.Shell VERSION 1.0 QML_FILES ${qml_paths})

target_compile_definitions(remotewm_shell_logic PRIVATE REMOTEWM_SHELL_HAVE_WAYLAND=${REMOTEWM_SHELL_HAVE_WAYLAND})
if(REMOTEWM_SHELL_HAVE_WAYLAND)
  target_sources(remotewm_shell_logic PRIVATE src/platform/wayland_capture_backend.cpp)
  target_link_libraries(remotewm_shell_logic PRIVATE remotewm_shell_wayland Qt6::GuiPrivate)
endif()

add_executable(remotewm-shell src/main.cpp)
target_link_libraries(remotewm-shell PRIVATE remotewm_shell_logic remotewm_shell_qmlplugin remotewm::build_flags)
remotewm_windows_executable(remotewm-shell "RemoteWM" GUI)

remotewm_add_test(remotewm_shell_tests
  SOURCES tests/test_main.cpp tests/fake_backend.h tests/agent_test.cpp tests/layout_test.cpp tests/input_test.cpp tests/windows_test.cpp
          tests/core_backend_test.cpp tests/desktop_test.cpp tests/transfer_test.cpp tests/onboarding_test.cpp tests/open_with_test.cpp
          tests/window_cursor_test.cpp
  DEPS remotewm_shell_logic remotewm_shell_qmlplugin remotewm::frame)
if(WIN32 AND TARGET remotewm_shell_tests)
  add_executable(remotewm_local_fixture tests/local_fixture_win.cpp)
  target_link_libraries(remotewm_local_fixture PRIVATE Qt6::Network user32 gdi32)
  add_dependencies(remotewm_shell_tests remotewm_local_fixture)
  # Linux desktop integration (XDG autostart file, D-Bus global Leader, tar bundles) has no Windows equivalent yet
  # (ADR 0016 phase 3).
  set_tests_properties(remotewm_shell_tests PROPERTIES ENVIRONMENT
    "GTEST_FILTER=-Onboarding.StartAtLoginWritesAndRemovesTheAutostartEntry:ProblemReport.*")
endif()

if(REMOTEWM_BUILD_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET remotewm-core
   AND TARGET remotewm AND TARGET remotewm-mock-worker)
  find_package(Python3 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME remotewm_mcp_stdio
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/mcp_stdio.py" "$<TARGET_FILE_DIR:remotewm-shell>")
    set_tests_properties(remotewm_mcp_stdio PROPERTIES LABELS integration SKIP_RETURN_CODE 77 TIMEOUT 90)
  endif()
endif()

if(REMOTEWM_BUILD_TESTS AND REMOTEWM_SHELL_HAVE_WAYLAND)
  # Protocol state transitions against an in-process mock compositor (libwayland-server): no display needed.
  if(REMOTEWM_WAYLAND_SERVER_FOUND)
    remotewm_wayland_generate(remotewm_wayland_server_glue server)
    remotewm_add_test(remotewm_shell_wayland_tests
      SOURCES tests/wayland_capture_test.cpp tests/mock_compositor.cpp tests/mock_compositor.h ${remotewm_wayland_server_glue}
      DEPS remotewm_shell_wayland PkgConfig::REMOTEWM_WAYLAND_SERVER)
    set_target_properties(remotewm_shell_wayland_tests PROPERTIES AUTOMOC OFF)
  endif()
  # remotewm-shell under a real compositor (weston on Xvfb, input injected with xdotool). Exits 77 = skipped when
  # weston, Xvfb or xdotool is missing or the compositor cannot start.
  add_test(NAME remotewm_shell_wayland_compositor
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/wayland_compositor_test.sh" "$<TARGET_FILE:remotewm-shell>"
            "${CMAKE_CURRENT_BINARY_DIR}/wayland-compositor-test")
  set_tests_properties(remotewm_shell_wayland_compositor PROPERTIES LABELS integration SKIP_RETURN_CODE 77 TIMEOUT 120)
  # remotewm-shell under headless KWin (`kwin_wayland --virtual`, private runtime/config): the shortcut inhibitor's
  # lifetime. Skipped (77) where KWin is not installed, as in the remotewm-dev image.
  add_test(NAME remotewm_shell_wayland_kwin
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/wayland_kwin_test.sh" "$<TARGET_FILE:remotewm-shell>"
            "${CMAKE_CURRENT_BINARY_DIR}/wayland-kwin-test")
  set_tests_properties(remotewm_shell_wayland_kwin PROPERTIES LABELS integration SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

include(tests/panel/panel_tests.cmake)  # remotewm_panel_tests (QtQuickTest) and remotewm-panel-gallery
