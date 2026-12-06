add_executable(remotewm-rdp-dump rdp_dump.cpp)
target_link_libraries(remotewm-rdp-dump PRIVATE remotewm::rdp_engine remotewm::build_flags)
