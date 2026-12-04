rws_add_library(rdp_engine
  SOURCES src/logic.cpp src/error_map.cpp src/engine.cpp
  DEPS rws::base
  PRIVATE_DEPS PkgConfig::RWS_FREERDP)
find_package(Threads REQUIRED)
target_link_libraries(rws_rdp_engine PUBLIC Threads::Threads)
rws_add_test(rws_rdp_engine_tests
  SOURCES tests/logic_test.cpp
  DEPS rws::rdp_engine PkgConfig::RWS_FREERDP)
