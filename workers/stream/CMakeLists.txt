# rws-stream-worker (client side of ADR 0013's native stream) and rws-stream-bench (plays core for any worker and
# measures input-to-pixels latency against rws-stream-probe).
if(NOT TARGET rws::stream OR NOT TARGET rws::ipc OR NOT TARGET rws::frame OR NOT TARGET rws::vault_ipc OR NOT TARGET rws::input)
  message(STATUS "rws stream worker: stream/ipc/frame/vault_ipc not configured; not built")
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(rws-stream-worker worker/main.cpp)
target_link_libraries(rws-stream-worker PRIVATE rws::stream rws::ipc rws::frame rws::vault_ipc rws::input Qt6::Core Qt6::Network rws::build_flags)
add_executable(rws-stream-bench bench/bench.cpp)
target_link_libraries(rws-stream-bench PRIVATE rws::ipc rws::frame rws::vault_ipc Qt6::Core Qt6::Network rws::build_flags)
