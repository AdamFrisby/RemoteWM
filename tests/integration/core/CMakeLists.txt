# Core integration tests (label: integration). Needs rws-core's lib and rws-mock-worker.
if(TARGET rws_core_integration_tests OR NOT TARGET rws::core_lib OR NOT TARGET rws-mock-worker)
  return()
endif()
add_executable(rws_core_integration_tests core_test.cpp)
target_link_libraries(rws_core_integration_tests PRIVATE rws::core_lib rws::frame GTest::gtest rws::build_flags)
add_dependencies(rws_core_integration_tests rws-mock-worker rws-core)
add_test(NAME rws_core_integration_tests COMMAND rws_core_integration_tests)
set_tests_properties(rws_core_integration_tests PROPERTIES LABELS "integration" TIMEOUT 180)
