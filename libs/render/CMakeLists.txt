find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick)
set(CMAKE_AUTOMOC ON)
rws_add_library(render
  SOURCES
    src/fit.cpp
    src/frame_latency.cpp
    src/frame_validation.cpp
    src/frame_source_registry.cpp
    src/remote_surface_item.cpp
    src/test_pattern_source.cpp
    src/shm_frame_source.cpp
    include/rws/render/frame_source_registry.h
    include/rws/render/remote_surface_item.h
  DEPS rws::base rws::frame rws::layout Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick)
rws_add_test(rws_render_tests SOURCES tests/fit_test.cpp tests/frame_latency_test.cpp DEPS rws::render)
# QRhi (semi-public since Qt 6.6, <rhi/qrhi.h> via GuiPrivate): persistent texture with dirty-rect uploads
# (docs/performance/latency.md). Without it the item falls back to re-creating the texture per frame.
if(TARGET rws_render)
  if(NOT TARGET Qt6::GuiPrivate)
    set(QT_NO_PRIVATE_MODULE_WARNING ON)
    find_package(Qt6 QUIET COMPONENTS GuiPrivate)
  endif()
  if(TARGET Qt6::GuiPrivate)
    target_link_libraries(rws_render PRIVATE Qt6::GuiPrivate)
    target_compile_definitions(rws_render PRIVATE RWS_RENDER_HAVE_RHI=1)
  endif()
endif()
