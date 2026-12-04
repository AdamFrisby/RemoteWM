find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick Network)
set(CMAKE_AUTOMOC ON)
if(COMMAND qt_policy)
  qt_policy(SET QTP0001 NEW)
  if(Qt6_VERSION VERSION_GREATER_EQUAL 6.8)
    qt_policy(SET QTP0004 NEW)
  endif()
endif()

# UI-independent shell logic (testable without a scene graph).
add_library(rws_shell_logic STATIC
  src/variant_list_model.cpp src/variant_list_model.h
  src/fuzzy.cpp src/fuzzy.h
  src/qt_input.cpp src/qt_input.h
  src/shell_settings.cpp src/shell_settings.h
  src/shell_backend.cpp src/shell_backend.h
  src/demo_backend.cpp src/demo_backend.h
  src/core_backend.cpp src/core_backend.h
  src/workspace_controller.cpp src/workspace_controller.h
  src/shell_controller.cpp src/shell_controller.h
  src/window_manager.cpp src/window_manager.h)
target_include_directories(rws_shell_logic PUBLIC src)
target_link_libraries(rws_shell_logic PUBLIC rws::base rws::render rws::proto rws::ipc rws::input rws::layout Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick PRIVATE rws::build_flags)

set(RWS_SHELL_QML
  Theme.qml DisplayWindow.qml SeamlessHost.qml Tile.qml StateOverlay.qml Chip.qml Hatch.qml TopRail.qml OverviewView.qml CommandPalette.qml
  LeaderHud.qml ZoneEditor.qml InspectorPanel.qml ShieldCurtain.qml Toasts.qml AddEndpointDialog.qml
  WorkspaceSwitcher.qml SeamlessWindow.qml SeamlessDock.qml PillButton.qml Field.qml KeyCap.qml IdentityDialog.qml)
set(qml_paths)
foreach(f IN LISTS RWS_SHELL_QML)
  set_source_files_properties(qml/${f} PROPERTIES QT_RESOURCE_ALIAS ${f})
  list(APPEND qml_paths qml/${f})
endforeach()
set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# The QML module is a static library so the executable and the multi-window test share the real windows.
qt_add_qml_module(rws_shell_qml STATIC URI Rws.Shell VERSION 1.0 QML_FILES ${qml_paths})

add_executable(rws-shell src/main.cpp)
target_link_libraries(rws-shell PRIVATE rws_shell_logic rws_shell_qmlplugin rws::build_flags)

rws_add_test(rws_shell_tests
  SOURCES tests/test_main.cpp tests/fake_backend.h tests/layout_test.cpp tests/input_test.cpp tests/windows_test.cpp
  DEPS rws_shell_logic rws_shell_qmlplugin)
