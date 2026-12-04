find_package(nlohmann_json REQUIRED)

rws_add_library(domain
  SOURCES src/model.cpp src/capabilities.cpp src/validation.cpp src/serialization.cpp src/commands.cpp src/audit.cpp
  DEPS rws::base nlohmann_json::nlohmann_json)

rws_add_test(rws_domain_tests
  SOURCES tests/model_test.cpp tests/capabilities_test.cpp tests/serialization_test.cpp tests/commands_test.cpp
          tests/audit_test.cpp
  DEPS rws::domain)
