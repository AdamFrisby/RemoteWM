# rws-synthetic-rfb-server: deterministic RFB test server (own MIT implementation, M0.5).
if(TARGET rws_rfb_testserver)
  add_executable(rws-synthetic-rfb-server main.cpp)
  target_link_libraries(rws-synthetic-rfb-server PRIVATE rws::rfb_testserver rws::build_flags)
endif()
