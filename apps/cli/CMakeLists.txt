# remotewm CLI (design §30.1). Talks to remotewm-core only through the local API; never opens
# the database or the vault.
find_package(Qt6 REQUIRED COMPONENTS Core Network)

add_library(remotewm_cli_lib STATIC src/mcp.cpp src/cli.cpp src/cli.h src/zip_writer.cpp src/zip_writer.h)
target_include_directories(remotewm_cli_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(remotewm_cli_lib PUBLIC remotewm::base remotewm::proto remotewm::ipc Qt6::Core Qt6::Network PRIVATE remotewm::build_flags)

add_executable(remotewm src/main.cpp)
target_link_libraries(remotewm PRIVATE remotewm_cli_lib remotewm::build_flags)
remotewm_windows_executable(remotewm "RemoteWM command line")

if(REMOTEWM_BUILD_TESTS)
  # Own main(): the fake core server needs a QCoreApplication.
  add_executable(remotewm_cli_tests tests/cli_tests.cpp)
  target_link_libraries(remotewm_cli_tests PRIVATE remotewm_cli_lib GTest::gtest remotewm::build_flags)
  add_test(NAME remotewm_cli_tests COMMAND remotewm_cli_tests)
  set_tests_properties(remotewm_cli_tests PROPERTIES LABELS "unit" TIMEOUT 120)
endif()
