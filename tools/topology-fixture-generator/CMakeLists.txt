# Emits JSON fixtures for the standard display topologies (design §3.3, §39.4).
if(TARGET rws::layout)
  add_executable(rws-topology-fixture-generator main.cpp)
  target_link_libraries(rws-topology-fixture-generator PRIVATE rws::layout rws::build_flags)
  if(RWS_BUILD_TESTS)
    add_test(NAME rws_topology_fixture_generator_smoke COMMAND rws-topology-fixture-generator --check)
    set_tests_properties(rws_topology_fixture_generator_smoke PROPERTIES LABELS "unit" TIMEOUT 60)
  endif()
endif()
