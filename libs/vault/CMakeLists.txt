find_package(PkgConfig REQUIRED)
pkg_check_modules(REMOTEWM_SODIUM REQUIRED IMPORTED_TARGET libsodium)
pkg_check_modules(REMOTEWM_LIBSECRET IMPORTED_TARGET libsecret-1)

if(WIN32)
  # DPAPI sealer, Win32 file security, anonymous-pipe one-shot channel (ADR 0016).
  set(_vault_platform_sources src/atomic_file_win.cpp src/one_shot_channel_win.cpp src/dpapi_sealer.cpp)
else()
  set(_vault_platform_sources src/atomic_file.cpp src/one_shot_channel.cpp)
endif()
remotewm_add_library(vault
  SOURCES
    src/secure_buffer.cpp
    src/record_crypto.cpp
    src/sealers.cpp
    src/secret_service_sealer.cpp
    src/vault.cpp
    ${_vault_platform_sources}
  DEPS remotewm::base
  PRIVATE_DEPS PkgConfig::REMOTEWM_SODIUM)
if(WIN32)
  target_compile_definitions(remotewm_vault PRIVATE SODIUM_STATIC=1)
  target_link_libraries(remotewm_vault PRIVATE crypt32 advapi32)
endif()
if(REMOTEWM_LIBSECRET_FOUND)
  target_link_libraries(remotewm_vault PRIVATE PkgConfig::REMOTEWM_LIBSECRET)
  target_compile_definitions(remotewm_vault PRIVATE REMOTEWM_VAULT_HAVE_LIBSECRET=1)
elseif(NOT WIN32)
  message(WARNING "libsecret-1 not found: SecretServiceSealer reports Unsupported")
endif()

remotewm_add_test(remotewm_vault_tests SOURCES tests/vault_test.cpp DEPS remotewm::vault)

# remotewm::vault_ipc: credential delivery over remotewm::ipc (one-shot fd attached to ProvideCredential).
# Kept out of remotewm::vault so the vault itself stays Qt-free. Only defined when libs/ipc is configured
# BEFORE this module (it is in the default module order); consumers should test `TARGET remotewm::vault_ipc`.
if(TARGET remotewm::ipc)
  add_library(remotewm_vault_ipc STATIC ipc/src/credential_delivery.cpp)
  add_library(remotewm::vault_ipc ALIAS remotewm_vault_ipc)
  target_include_directories(remotewm_vault_ipc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/ipc/include)
  target_link_libraries(remotewm_vault_ipc PUBLIC remotewm::vault remotewm::ipc remotewm::proto PRIVATE remotewm::build_flags)
  if(REMOTEWM_BUILD_TESTS)
    # Own main(): needs a QCoreApplication.
    if(WIN32)
      add_executable(remotewm_vault_ipc_tests ipc/tests/credential_delivery_win_test.cpp)  # ADR 0016
    else()
      add_executable(remotewm_vault_ipc_tests ipc/tests/credential_delivery_test.cpp)
    endif()
    target_link_libraries(remotewm_vault_ipc_tests PRIVATE remotewm::vault_ipc GTest::gtest remotewm::build_flags)
    add_test(NAME remotewm_vault_ipc_tests COMMAND remotewm_vault_ipc_tests)
    set_tests_properties(remotewm_vault_ipc_tests PROPERTIES LABELS "unit" TIMEOUT 120)
  endif()
endif()
