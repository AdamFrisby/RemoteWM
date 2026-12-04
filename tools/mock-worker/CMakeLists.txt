# rws-mock-worker: test/demo worker implementing docs/protocol/worker-launch.md.
if(TARGET rws-mock-worker OR NOT TARGET rws::frame OR NOT TARGET rws::ipc OR NOT TARGET rws::vault_ipc)
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(rws-mock-worker main.cpp)
target_link_libraries(rws-mock-worker PRIVATE rws::base rws::proto rws::ipc rws::frame rws::vault_ipc Qt6::Core Qt6::Network rws::build_flags)
