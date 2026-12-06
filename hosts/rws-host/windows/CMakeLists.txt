# rws-host.exe: Win32 backend + program (mingw-w64, static: no MinGW / MSVC runtime DLLs).
enable_language(RC)
add_executable(rws-host WIN32 main.cpp win_backend.cpp apps.cpp tray.cpp win_util.cpp rws-host.rc)
# RemoteWM native stream (ADR 0013): DXGI capture + desktop input + in-process sender (libs/stream, tiles + AEAD UDP).
if(TARGET rws::stream)
  target_sources(rws-host PRIVATE stream_capture_dxgi.cpp stream_input_win.cpp stream_service_win.cpp)
  target_compile_definitions(rws-host PRIVATE RWS_HOST_STREAM=1)
  target_link_libraries(rws-host PRIVATE rws::stream d3d11 dxgi winmm mswsock)
else()
  message(STATUS "rws-host: libs/stream not configured; built without the native stream")
endif()
target_compile_definitions(rws-host PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_link_libraries(rws-host PRIVATE rws::host_core rws_companion_state rws_companion_common
                      user32 gdi32 shell32 ole32 uuid comctl32 dwmapi advapi32 ws2_32 crypt32 bcrypt rws::build_flags)
target_link_options(rws-host PRIVATE -static -static-libgcc -static-libstdc++ -municode)
set_target_properties(rws-host PROPERTIES OUTPUT_NAME rws-host)
