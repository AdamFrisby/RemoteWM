find_package(nlohmann_json REQUIRED)

remotewm_add_library(domain
  SOURCES src/model.cpp src/capabilities.cpp src/validation.cpp src/serialization.cpp src/commands.cpp src/audit.cpp
  DEPS remotewm::base nlohmann_json::nlohmann_json)

remotewm_add_test(remotewm_domain_tests
  SOURCES tests/model_test.cpp tests/capabilities_test.cpp tests/serialization_test.cpp tests/commands_test.cpp
          tests/audit_test.cpp
  DEPS remotewm::domain)
