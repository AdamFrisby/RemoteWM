# Desktop mode window-manager logic (ADR 0010): pure C++23, no Qt.
rws_add_library(desktop
  SOURCES src/window_model.cpp src/snap.cpp src/placement.cpp src/switcher.cpp src/taskbar.cpp)
rws_add_test(rws_desktop_tests
  SOURCES tests/window_model_test.cpp tests/snap_test.cpp tests/placement_test.cpp tests/switcher_test.cpp
          tests/taskbar_test.cpp
  DEPS rws::desktop)
