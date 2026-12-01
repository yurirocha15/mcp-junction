find_package(GTest CONFIG QUIET)
if(NOT GTest_FOUND)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.18.0)
  set(INSTALL_GTEST
      OFF
      CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()
include(GoogleTest)

# The upstream server the tests run the gateway against, over standard input and
# output.
add_executable(junction-fixture fixtures/fixture_main.cpp
                                support/fixture_server.cpp)
target_include_directories(junction-fixture
                           PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(junction-fixture PRIVATE mcp::sdk_static)
# The tests ask and answer the questions of earlier protocol revisions, which
# the SDK marks deprecated.
target_compile_definitions(junction-fixture
                           PRIVATE MCP_DISABLE_DEPRECATION_ATTRIBUTES)

add_library(
  junction-test-support STATIC
  support/fixture_server.cpp support/gateway_runner.cpp
  support/scripted_upstream.cpp support/test_helpers.cpp
  support/test_issuer.cpp support/test_pki.cpp)
target_include_directories(junction-test-support
                           PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(
  junction-test-support
  PUBLIC mcp-junction-core GTest::gtest
  PRIVATE OpenSSL::Crypto junction-jwt)
# Sanitizers keep freed memory aside, so memory bounds hold only without them.
if(MCP_JUNCTION_SANITIZE OR MCP_JUNCTION_TSAN)
  set(_junction_memory_bounds 0)
else()
  set(_junction_memory_bounds 1)
endif()
target_compile_definitions(
  junction-test-support
  PUBLIC MCP_DISABLE_DEPRECATION_ATTRIBUTES
         JUNCTION_MEMORY_BOUNDS=${_junction_memory_bounds}
         JUNCTION_FIXTURE_PROGRAM="$<TARGET_FILE:junction-fixture>"
         JUNCTION_BINARY="$<TARGET_FILE:mcp-junction>"
         JUNCTION_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")

# One program per label, so ctest -L selects them.
function(junction_add_tests target label timeout)
  add_executable(${target} ${ARGN})
  target_link_libraries(${target} PRIVATE junction-test-support
                                          GTest::gtest_main)
  add_dependencies(${target} junction-fixture mcp-junction)
  gtest_discover_tests(
    ${target} DISCOVERY_TIMEOUT 60
    PROPERTIES LABELS ${label}
    TIMEOUT ${timeout})
endfunction()

junction_add_tests(junction-unit-tests unit 300 unit/unit_test.cpp)
junction_add_tests(junction-integration-tests integration 300
                   integration/integration_test.cpp integration/reload_test.cpp)
junction_add_tests(
  junction-security-tests security 300 integration/security_test.cpp
  integration/client_oauth_test.cpp)
junction_add_tests(junction-observability-tests observability 300
                   integration/observability_test.cpp)
junction_add_tests(junction-concurrency-tests concurrency 600
                   integration/concurrency_test.cpp)
junction_add_tests(junction-e2e-tests e2e 600 e2e/e2e_test.cpp)
