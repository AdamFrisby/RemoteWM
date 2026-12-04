# rws CLI (design §30.1). Talks to rws-core only through the local API; never opens
# the database or the vault.
find_package(Qt6 REQUIRED COMPONENTS Core Network)

add_library(rws_cli_lib STATIC src/cli.cpp src/cli.h src/zip_writer.cpp src/zip_writer.h)
target_include_directories(rws_cli_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(rws_cli_lib PUBLIC rws::base rws::proto rws::ipc Qt6::Core Qt6::Network PRIVATE rws::build_flags)

add_executable(rws src/main.cpp)
target_link_libraries(rws PRIVATE rws_cli_lib rws::build_flags)

if(RWS_BUILD_TESTS)
  # Own main(): the fake core server needs a QCoreApplication.
  add_executable(rws_cli_tests tests/cli_tests.cpp)
  target_link_libraries(rws_cli_tests PRIVATE rws_cli_lib GTest::gtest rws::build_flags)
  add_test(NAME rws_cli_tests COMMAND rws_cli_tests)
  set_tests_properties(rws_cli_tests PROPERTIES LABELS "unit" TIMEOUT 120)
endif()
