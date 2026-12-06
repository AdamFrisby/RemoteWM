find_package(SQLite3 REQUIRED)

remotewm_add_library(storage
  SOURCES src/database.cpp src/migrations.cpp src/tables.cpp src/repositories.cpp
          src/store.cpp src/export.cpp src/testing.cpp
  DEPS remotewm::base
  PRIVATE_DEPS SQLite::SQLite3)

remotewm_add_test(remotewm_storage_tests
  SOURCES tests/storage_test.cpp
  DEPS remotewm::storage)
