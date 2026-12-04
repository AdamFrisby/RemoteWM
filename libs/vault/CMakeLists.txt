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
