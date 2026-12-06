# remotewm-mock-worker: test/demo worker implementing docs/protocol/worker-launch.md.
if(TARGET remotewm-mock-worker OR NOT TARGET remotewm::frame OR NOT TARGET remotewm::ipc OR NOT TARGET remotewm::vault_ipc)
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(remotewm-mock-worker main.cpp)
target_link_libraries(remotewm-mock-worker PRIVATE remotewm::base remotewm::proto remotewm::ipc remotewm::frame remotewm::vault_ipc Qt6::Core Qt6::Network remotewm::build_flags)
