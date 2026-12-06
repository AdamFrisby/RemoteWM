# remotewm-rdp-worker: IPC wrapper around the engine (docs/protocol/worker-launch.md).
if(NOT TARGET remotewm::ipc OR NOT TARGET remotewm::frame OR NOT TARGET remotewm::input OR NOT TARGET remotewm::vault_ipc)
  message(STATUS "remotewm rdp: ipc/frame/input/vault(_ipc) modules not configured, remotewm-rdp-worker not built")
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(remotewm-rdp-worker main.cpp)
target_link_libraries(remotewm-rdp-worker PRIVATE remotewm::rdp_engine remotewm::ipc remotewm::frame remotewm::input remotewm::vault_ipc Qt6::Core Qt6::Network
                      remotewm::build_flags)
remotewm_windows_executable(remotewm-rdp-worker "RemoteWM RDP session" GUI)
