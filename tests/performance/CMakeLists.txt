# Performance and soak sanity for rws-core (PERF-006 / PERF-007), driven against the real
# rws-core binary with rws-mock-worker sessions. Labels: performance (both), soak.
#   RWS_PERF_SECONDS (default 10), RWS_SOAK_SECONDS (default 120), RWS_SOAK_KILL_INTERVAL_MS (default 4000)
if(TARGET rws_perf_tests OR NOT TARGET rws-core OR NOT TARGET rws-mock-worker OR NOT TARGET rws::ipc)
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(rws_perf_tests perf_test.cpp)
target_link_libraries(rws_perf_tests PRIVATE rws::base rws::proto rws::ipc Qt6::Core Qt6::Network GTest::gtest rws::build_flags)
add_dependencies(rws_perf_tests rws-core rws-mock-worker)
add_test(NAME rws_perf_workload COMMAND rws_perf_tests --gtest_filter=PerfWorkload.*)
set_tests_properties(rws_perf_workload PROPERTIES LABELS "performance" TIMEOUT 300 RUN_SERIAL TRUE)
add_test(NAME rws_perf_soak COMMAND rws_perf_tests --gtest_filter=PerfSoak.*)
set_tests_properties(rws_perf_soak PROPERTIES LABELS "performance;soak" TIMEOUT 3600 RUN_SERIAL TRUE)
