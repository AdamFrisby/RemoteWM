# Desktop-mode panel (stream "panel"): task bar, launcher and their parts. Included by apps/shell/CMakeLists.txt
# before qt_add_qml_module() (and by tests/panel/CMakeLists.txt, the stand-alone panel build); appends to
# `qml_paths`. Files are aliased flat like the rest of RemoteWM.Shell, so the desktop surface can use `Taskbar {}` / `StartMenu {}` or a Loader with source "Taskbar.qml" / "StartMenu.qml".
set(REMOTEWM_SHELL_PANEL_QML
  Taskbar.qml StartMenu.qml
  TaskButton.qml TaskPreview.qml WindowThumb.qml JumpList.qml PagerWidget.qml
  HostChip.qml HostPopup.qml LoadMeter.qml CalendarPopup.qml
  PanelPopup.qml PanelMenu.qml PanelTooltip.qml PanelButton.qml PanelIcon.qml
  HoverIntent.qml KeyedModel.qml PanelContext.qml PanelFormat.qml PanelLogic.qml)
foreach(f IN LISTS REMOTEWM_SHELL_PANEL_QML)
  set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/${f} PROPERTIES QT_RESOURCE_ALIAS ${f})
  list(APPEND qml_paths ${CMAKE_CURRENT_LIST_DIR}/${f})
endforeach()
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/PanelFormat.qml ${CMAKE_CURRENT_LIST_DIR}/PanelLogic.qml
  ${CMAKE_CURRENT_LIST_DIR}/PanelContext.qml
  PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
