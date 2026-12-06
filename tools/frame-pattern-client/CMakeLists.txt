if(TARGET remotewm::frame)
  add_executable(remotewm-frame-pattern main.cpp)
  target_link_libraries(remotewm-frame-pattern PRIVATE remotewm::frame remotewm::build_flags)
endif()
