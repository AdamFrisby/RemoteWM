# remotewm-stream-worker (client side of ADR 0013's native stream) and remotewm-stream-bench (plays core for any worker and
# measures input-to-pixels latency against remotewm-stream-probe).
if(NOT TARGET remotewm::stream OR NOT TARGET remotewm::ipc OR NOT TARGET remotewm::frame OR NOT TARGET remotewm::vault_ipc OR NOT TARGET remotewm::input)
  message(STATUS "remotewm stream worker: stream/ipc/frame/vault_ipc not configured; not built")
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(remotewm-stream-worker worker/main.cpp)
target_link_libraries(remotewm-stream-worker PRIVATE remotewm::stream remotewm::ipc remotewm::frame remotewm::vault_ipc remotewm::input Qt6::Core Qt6::Network remotewm::build_flags)
if(WIN32)
  target_sources(remotewm-stream-worker PRIVATE worker/shared_video_win.cpp)
  target_link_libraries(remotewm-stream-worker PRIVATE d3d11 dxgi ole32 winmm)  # timeBeginPeriod
  remotewm_windows_executable(remotewm-stream-worker "RemoteWM stream session" GUI)
  return()  # the latency bench plays core with POSIX process tools; Linux only
endif()
add_executable(remotewm-stream-bench bench/bench.cpp)
target_link_libraries(remotewm-stream-bench PRIVATE remotewm::ipc remotewm::frame remotewm::vault_ipc Qt6::Core Qt6::Network remotewm::build_flags)
