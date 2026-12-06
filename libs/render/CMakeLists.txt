find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick)
set(CMAKE_AUTOMOC ON)
remotewm_add_library(render
  SOURCES
    src/fit.cpp
    src/frame_latency.cpp
    src/frame_validation.cpp
    src/frame_source_registry.cpp
    src/remote_surface_item.cpp
    src/test_pattern_source.cpp
    src/shm_frame_source.cpp
    include/remotewm/render/frame_source_registry.h
    include/remotewm/render/remote_surface_item.h
  DEPS remotewm::base remotewm::frame remotewm::layout Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick)
remotewm_add_test(remotewm_render_tests SOURCES tests/fit_test.cpp tests/frame_latency_test.cpp DEPS remotewm::render)
# QRhi (semi-public since Qt 6.6, <rhi/qrhi.h> via GuiPrivate): persistent texture with dirty-rect uploads
# (docs/performance/latency.md). Without it the item falls back to re-creating the texture per frame.
if(TARGET remotewm_render)
  if(NOT TARGET Qt6::GuiPrivate)
    set(QT_NO_PRIVATE_MODULE_WARNING ON)
    find_package(Qt6 QUIET COMPONENTS GuiPrivate)
  endif()
  if(TARGET Qt6::GuiPrivate)
    target_link_libraries(remotewm_render PRIVATE Qt6::GuiPrivate)
    target_compile_definitions(remotewm_render PRIVATE REMOTEWM_RENDER_HAVE_RHI=1)
  endif()
endif()
