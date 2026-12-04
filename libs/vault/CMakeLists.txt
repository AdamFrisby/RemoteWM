find_package(PkgConfig REQUIRED)
pkg_check_modules(RWS_SODIUM REQUIRED IMPORTED_TARGET libsodium)
pkg_check_modules(RWS_LIBSECRET IMPORTED_TARGET libsecret-1)

rws_add_library(vault
  SOURCES
    src/secure_buffer.cpp
    src/atomic_file.cpp
    src/record_crypto.cpp
    src/sealers.cpp
    src/secret_service_sealer.cpp
    src/vault.cpp
    src/one_shot_channel.cpp
  DEPS rws::base
  PRIVATE_DEPS PkgConfig::RWS_SODIUM)
if(RWS_LIBSECRET_FOUND)
  target_link_libraries(rws_vault PRIVATE PkgConfig::RWS_LIBSECRET)
  target_compile_definitions(rws_vault PRIVATE RWS_VAULT_HAVE_LIBSECRET=1)
else()
  message(WARNING "libsecret-1 not found: SecretServiceSealer reports Unsupported")
endif()

rws_add_test(rws_vault_tests SOURCES tests/vault_test.cpp DEPS rws::vault)

# rws::vault_ipc: credential delivery over rws::ipc (one-shot fd attached to ProvideCredential).
# Kept out of rws::vault so the vault itself stays Qt-free. Only defined when libs/ipc is configured
# BEFORE this module (it is in the default module order); consumers should test `TARGET rws::vault_ipc`.
if(TARGET rws::ipc)
  add_library(rws_vault_ipc STATIC ipc/src/credential_delivery.cpp)
  add_library(rws::vault_ipc ALIAS rws_vault_ipc)
  target_include_directories(rws_vault_ipc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/ipc/include)
  target_link_libraries(rws_vault_ipc PUBLIC rws::vault rws::ipc rws::proto PRIVATE rws::build_flags)
  if(RWS_BUILD_TESTS)
    # Own main(): needs a QCoreApplication.
    add_executable(rws_vault_ipc_tests ipc/tests/credential_delivery_test.cpp)
    target_link_libraries(rws_vault_ipc_tests PRIVATE rws::vault_ipc GTest::gtest rws::build_flags)
    add_test(NAME rws_vault_ipc_tests COMMAND rws_vault_ipc_tests)
    set_tests_properties(rws_vault_ipc_tests PROPERTIES LABELS "unit" TIMEOUT 120)
  endif()
endif()
