# rws::transfer — file drag-and-drop transfers (ADR 0012): manifests, sanitisation, staging, range-read sender /
# receiver, lazy tree. Pure C++23 (no Qt); staging and file descriptors are POSIX.
rws_add_library(transfer
  SOURCES src/manifest.cpp src/sanitize.cpp src/messages.cpp src/staging_posix.cpp src/sender.cpp src/receiver.cpp
          src/lazy_tree.cpp
  DEPS rws::base)
rws_add_test(rws_transfer_tests
  SOURCES tests/manifest_test.cpp tests/sanitize_test.cpp tests/messages_test.cpp tests/staging_test.cpp
          tests/transfer_test.cpp
  DEPS rws::transfer)
