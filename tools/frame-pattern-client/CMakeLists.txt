if(TARGET rws::frame)
  add_executable(rws-frame-pattern main.cpp)
  target_link_libraries(rws-frame-pattern PRIVATE rws::frame rws::build_flags)
endif()
