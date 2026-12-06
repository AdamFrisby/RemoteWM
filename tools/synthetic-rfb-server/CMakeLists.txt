# remotewm-synthetic-rfb-server: deterministic RFB test server (own MIT implementation, M0.5).
if(TARGET remotewm_rfb_testserver)
  add_executable(remotewm-synthetic-rfb-server main.cpp)
  target_link_libraries(remotewm-synthetic-rfb-server PRIVATE remotewm::rfb_testserver remotewm::build_flags)
endif()
