# Stand-alone build of the desktop-mode panel: the panel QML (apps/shell/qml/desktop/panel), the handful of shared
# shell components it uses, its QtQuickTest suite and the screenshot gallery — nothing else of the shell, so the
# panel can be built and tested on its own:
#   scripts/dev.sh cmake -S apps/shell/tests/panel -B /mnt/data/RemoteWM/build/panel-standalone -G Ninja
#   scripts/dev.sh cmake --build /mnt/data/RemoteWM/build/panel-standalone
#   scripts/dev.sh ctest --test-dir /mnt/data/RemoteWM/build/panel-standalone --output-on-failure
# The regular build gets the same targets through apps/shell/CMakeLists.txt (include of panel_tests.cmake).
cmake_minimum_required(VERSION 3.28)
project(RemoteWMPanelStandalone LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_AUTOMOC ON)
find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick)
qt_policy(SET QTP0001 NEW)
if(Qt6_VERSION VERSION_GREATER_EQUAL 6.8)
  qt_policy(SET QTP0004 NEW)
endif()
enable_testing()
set(REMOTEWM_BUILD_TESTS ON)

set(shell_qml ${CMAKE_CURRENT_SOURCE_DIR}/../../qml)
set(qml_paths)
foreach(f Theme.qml Chip.qml KeyCap.qml Hatch.qml TransfersTray.qml TransferRow.qml TransferGlyph.qml)  # the shared shell components the panel uses
  set_source_files_properties(${shell_qml}/${f} PROPERTIES QT_RESOURCE_ALIAS ${f})
  list(APPEND qml_paths ${shell_qml}/${f})
endforeach()
set_source_files_properties(${shell_qml}/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
include(${shell_qml}/desktop/panel/panel.cmake)
qt_add_qml_module(remotewm_shell_qml STATIC URI RemoteWM.Shell VERSION 1.0 QML_FILES ${qml_paths})
include(panel_tests.cmake)
