# remotewm-vnc-worker: IPC wrapper around the RFB engine (docs/protocol/worker-launch.md).
if(NOT TARGET remotewm::ipc OR NOT TARGET remotewm::frame OR NOT TARGET remotewm::input OR NOT TARGET remotewm::vault_ipc)
  message(STATUS "remotewm vnc: ipc/frame/input/vault(_ipc) modules not configured, remotewm-vnc-worker not built")
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(remotewm-vnc-worker main.cpp)
target_link_libraries(remotewm-vnc-worker PRIVATE remotewm::rfb remotewm::ipc remotewm::frame remotewm::input remotewm::vault_ipc Qt6::Core Qt6::Network
                      remotewm::build_flags)
remotewm_windows_executable(remotewm-vnc-worker "RemoteWM VNC session" GUI)
