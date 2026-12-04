add_executable(rws-rdp-dump rdp_dump.cpp)
target_link_libraries(rws-rdp-dump PRIVATE rws::rdp_engine rws::build_flags)
