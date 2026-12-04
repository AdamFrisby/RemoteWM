find_package(SQLite3 REQUIRED)

rws_add_library(storage
  SOURCES src/database.cpp src/migrations.cpp src/tables.cpp src/repositories.cpp
          src/store.cpp src/export.cpp src/testing.cpp
  DEPS rws::base
  PRIVATE_DEPS SQLite::SQLite3)

rws_add_test(rws_storage_tests
  SOURCES tests/storage_test.cpp
  DEPS rws::storage)
