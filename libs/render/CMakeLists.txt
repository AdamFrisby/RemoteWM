find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick)
set(CMAKE_AUTOMOC ON)
rws_add_library(render
  SOURCES
    src/fit.cpp
    src/frame_validation.cpp
    src/frame_source_registry.cpp
    src/remote_surface_item.cpp
    src/test_pattern_source.cpp
    src/shm_frame_source.cpp
    include/rws/render/frame_source_registry.h
    include/rws/render/remote_surface_item.h
  DEPS rws::base rws::frame rws::layout Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick)
rws_add_test(rws_render_tests SOURCES tests/fit_test.cpp DEPS rws::render)
