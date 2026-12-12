# remotewm-host.exe: Win32 backend + program (mingw-w64, static: no MinGW / MSVC runtime DLLs).
enable_language(RC)
# ADR 0014: the optional RemoteWM Host Service (service_win.cpp) and the attached per-user mode (agent_pipe.cpp).
add_executable(remotewm-host WIN32 main.cpp win_backend.cpp desktop_channel.cpp file_drop.cpp window_capture.cpp apps.cpp tray.cpp win_util.cpp service_win.cpp agent_pipe.cpp remotewm-host.rc)
# RemoteWM native stream (ADR 0013): DXGI capture + desktop input + in-process sender (libs/stream, tiles + AEAD UDP).
if(TARGET remotewm::stream)
  target_sources(remotewm-host PRIVATE stream_capture_dxgi.cpp stream_input_win.cpp stream_service_win.cpp session_helper_win.cpp)
  target_compile_definitions(remotewm-host PRIVATE REMOTEWM_HOST_STREAM=1)
  target_link_libraries(remotewm-host PRIVATE remotewm::stream d3d11 dxgi winmm mswsock)
else()
  message(STATUS "remotewm-host: libs/stream not configured; built without the native stream")
endif()
target_compile_definitions(remotewm-host PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_link_libraries(remotewm-host PRIVATE remotewm::host_core remotewm_companion_state remotewm_companion_common
                      d3d11 dxgi runtimeobject mmdevapi winmm user32 gdi32 shell32 ole32 uuid comctl32 dwmapi advapi32 wtsapi32 ws2_32 crypt32 bcrypt remotewm::build_flags)
target_link_options(remotewm-host PRIVATE -static -static-libgcc -static-libstdc++ -municode)
set_target_properties(remotewm-host PROPERTIES OUTPUT_NAME remotewm-host)
