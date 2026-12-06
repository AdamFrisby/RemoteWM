# remotewm::transfer — file drag-and-drop transfers (ADR 0012): manifests, sanitisation, staging, range-read sender /
# receiver, lazy tree. Pure C++23 (no Qt). Staging, the receiver and descriptor sources are POSIX; on Windows only
# the portable part (manifests, sanitisation, message codec, sender state machine) is built for now (ADR 0012
# phase 3 adds the Windows staging / cfapi side).
if(TARGET remotewm_transfer)  # already pulled in by libs/seamless
  return()
endif()
set(REMOTEWM_TRANSFER_SOURCES src/manifest.cpp src/sanitize.cpp src/messages.cpp src/sender.cpp)
if(NOT WIN32)
  list(APPEND REMOTEWM_TRANSFER_SOURCES src/fd_source_posix.cpp src/staging_posix.cpp src/receiver.cpp src/lazy_tree.cpp)
endif()
remotewm_add_library(transfer SOURCES ${REMOTEWM_TRANSFER_SOURCES} DEPS remotewm::base)
if(NOT WIN32)
  remotewm_add_test(remotewm_transfer_tests
    SOURCES tests/manifest_test.cpp tests/sanitize_test.cpp tests/messages_test.cpp tests/staging_test.cpp
            tests/transfer_test.cpp
    DEPS remotewm::transfer)
endif()
