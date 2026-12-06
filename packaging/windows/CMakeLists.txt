# Windows controller installer (ADR 0016 decision 5): remotewm-setup.exe, a per-user self-extracting installer /
# uninstaller. The deploy tree is appended by `scripts/winsdk.sh installer`; see setup/setup.cpp.
if(NOT WIN32)
  return()
endif()
find_package(ZLIB REQUIRED)
add_executable(remotewm-setup WIN32 setup/setup.cpp)
target_compile_definitions(remotewm-setup PRIVATE REMOTEWM_SETUP_VERSION="${PROJECT_VERSION}" UNICODE _UNICODE)
target_link_libraries(remotewm-setup PRIVATE ZLIB::ZLIB shell32 ole32 uuid advapi32 remotewm::build_flags)
target_link_options(remotewm-setup PRIVATE -municode -static)
remotewm_windows_executable(remotewm-setup "RemoteWM Setup" GUI)
