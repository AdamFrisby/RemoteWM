# rws-vnc-worker: IPC wrapper around the RFB engine (docs/protocol/worker-launch.md).
if(NOT TARGET rws::ipc OR NOT TARGET rws::frame OR NOT TARGET rws::input OR NOT TARGET rws::vault_ipc)
  message(STATUS "rws vnc: ipc/frame/input/vault(_ipc) modules not configured, rws-vnc-worker not built")
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(rws-vnc-worker main.cpp)
target_link_libraries(rws-vnc-worker PRIVATE rws::rfb rws::ipc rws::frame rws::input rws::vault_ipc Qt6::Core Qt6::Network
                      rws::build_flags)
