# Latency lab (docs/performance/latency.md): black-box input-to-photon measurement tools. Plain C + Xlib, no
# product code. scripts/latency.sh builds these in the lab image directly; this target only keeps them compiling
# in the normal tree.
find_package(X11 QUIET)
if(NOT X11_FOUND OR NOT X11_Xtst_FOUND OR NOT X11_Xdamage_FOUND OR NOT X11_Xfixes_FOUND OR NOT X11_Xext_FOUND)
  message(STATUS "latency-lab: skipped (needs X11, Xtst, Xdamage, Xfixes, Xext dev headers)")
  return()
endif()
add_executable(remotewm-latency-probe probe.c)
target_link_libraries(remotewm-latency-probe PRIVATE X11::X11 X11::Xext)
add_executable(remotewm-latency-harness harness.c)
target_link_libraries(remotewm-latency-harness PRIVATE X11::X11 X11::Xext X11::Xtst X11::Xdamage X11::Xfixes m)
add_executable(remotewm-latency-clockcheck clockcheck.c)
add_executable(remotewm-latency-cursorshot cursorshot.c)
target_link_libraries(remotewm-latency-cursorshot PRIVATE X11::X11 X11::Xfixes)
foreach(t remotewm-latency-probe remotewm-latency-harness remotewm-latency-clockcheck remotewm-latency-cursorshot)
  target_compile_options(${t} PRIVATE -O2 -Wall -Wextra)
endforeach()
