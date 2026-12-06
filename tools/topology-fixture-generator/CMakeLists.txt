# Emits JSON fixtures for the standard display topologies (design §3.3, §39.4).
if(TARGET remotewm::layout)
  add_executable(remotewm-topology-fixture-generator main.cpp)
  target_link_libraries(remotewm-topology-fixture-generator PRIVATE remotewm::layout remotewm::build_flags)
  if(REMOTEWM_BUILD_TESTS)
    add_test(NAME remotewm_topology_fixture_generator_smoke COMMAND remotewm-topology-fixture-generator --check)
    set_tests_properties(remotewm_topology_fixture_generator_smoke PROPERTIES LABELS "unit" TIMEOUT 60)
  endif()
endif()
