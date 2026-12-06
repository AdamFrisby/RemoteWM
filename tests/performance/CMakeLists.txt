# Performance and soak sanity for remotewm-core (PERF-006 / PERF-007), driven against the real
# remotewm-core binary with remotewm-mock-worker sessions. Labels: performance (both), soak.
#   REMOTEWM_PERF_SECONDS (default 10), REMOTEWM_SOAK_SECONDS (default 120), REMOTEWM_SOAK_KILL_INTERVAL_MS (default 4000)
if(TARGET remotewm_perf_tests OR NOT TARGET remotewm-core OR NOT TARGET remotewm-mock-worker OR NOT TARGET remotewm::ipc)
  return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network)
add_executable(remotewm_perf_tests perf_test.cpp)
target_link_libraries(remotewm_perf_tests PRIVATE remotewm::base remotewm::proto remotewm::ipc Qt6::Core Qt6::Network GTest::gtest remotewm::build_flags)
add_dependencies(remotewm_perf_tests remotewm-core remotewm-mock-worker)
if(REMOTEWM_SANITIZE)  # budgets are meaningless under sanitizers; functional checks still run
  target_compile_definitions(remotewm_perf_tests PRIVATE REMOTEWM_SANITIZED_BUILD=1)
endif()
add_test(NAME remotewm_perf_workload COMMAND remotewm_perf_tests --gtest_filter=PerfWorkload.*)
set_tests_properties(remotewm_perf_workload PROPERTIES LABELS "performance" TIMEOUT 300 RUN_SERIAL TRUE)
add_test(NAME remotewm_perf_soak COMMAND remotewm_perf_tests --gtest_filter=PerfSoak.*)
set_tests_properties(remotewm_perf_soak PROPERTIES LABELS "performance;soak" TIMEOUT 3600 RUN_SERIAL TRUE)
