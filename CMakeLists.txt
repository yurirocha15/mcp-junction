cmake_minimum_required(VERSION 3.20)

project(
  mcp-junction
  VERSION 0.1.0
  DESCRIPTION
    "MCP gateway: one endpoint for the tools, prompts and resources of many MCP servers"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE
      Release
      CACHE STRING "Build type" FORCE)
endif()

option(MCP_JUNCTION_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(MCP_JUNCTION_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(MCP_JUNCTION_TSAN "Build with ThreadSanitizer" OFF)
option(MCP_JUNCTION_BUILD_BENCH "Build the benchmark's upstream server" OFF)
option(MCP_JUNCTION_BENCH_STATIC
       "Link the benchmark's upstream server statically, C library included"
       OFF)
# The SDK commit the gateway builds against. MCP_JUNCTION_SDK_GIT_TAG overrides
# it, so a changed pin reaches existing build directories too.
set(_junction_sdk_pin "1957873b54c651183d09b22c0f3648b039ac33a6")
set(MCP_JUNCTION_SDK_GIT_TAG
    ""
    CACHE STRING "mcp-cpp-sdk commit or tag to fetch instead of the pinned one")
if(MCP_JUNCTION_SDK_GIT_TAG)
  set(_junction_sdk_tag "${MCP_JUNCTION_SDK_GIT_TAG}")
else()
  set(_junction_sdk_tag "${_junction_sdk_pin}")
endif()

if(MCP_JUNCTION_SANITIZE AND MCP_JUNCTION_TSAN)
  message(
    FATAL_ERROR "MCP_JUNCTION_SANITIZE and MCP_JUNCTION_TSAN exclude each other"
  )
endif()
if(MCP_JUNCTION_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                      -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
endif()
if(MCP_JUNCTION_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

# Link the SDK statically, so the gateway is one binary. Its own tests and
# examples are not built.
set(MCP_CPP_SDK_BUILD_SHARED
    OFF
    CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF)
set(BUILD_EXAMPLES OFF)
include(FetchContent)
FetchContent_Declare(
  mcp-cpp-sdk
  GIT_REPOSITORY https://github.com/yurirocha15/mcp-cpp-sdk.git
  GIT_TAG ${_junction_sdk_tag})
FetchContent_MakeAvailable(mcp-cpp-sdk)
unset(BUILD_TESTING)
unset(BUILD_EXAMPLES)

configure_file(
  src/version.hpp.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/junction/version.hpp" @ONLY)

add_library(
  mcp-junction-core STATIC
  src/admin.cpp
  src/admission.cpp
  src/auth.cpp
  src/catalog.cpp
  src/circuit.cpp
  src/config.cpp
  src/gateway.cpp
  src/log.cpp
  src/metrics.cpp
  src/naming.cpp
  src/sanitize.cpp
  src/tls.cpp
  src/upstream.cpp
  src/uri_codec.cpp)
target_include_directories(
  mcp-junction-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src"
                           "${CMAKE_CURRENT_BINARY_DIR}/generated")
find_package(OpenSSL 3 REQUIRED)
target_link_libraries(
  mcp-junction-core
  PUBLIC mcp::sdk_static
  PRIVATE OpenSSL::Crypto)
if(MSVC)
  target_compile_options(mcp-junction-core PRIVATE /W4)
else()
  target_compile_options(mcp-junction-core PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(mcp-junction src/main.cpp)
target_link_libraries(mcp-junction PRIVATE mcp-junction-core)

include(GNUInstallDirs)
install(TARGETS mcp-junction RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if(MCP_JUNCTION_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(MCP_JUNCTION_BUILD_BENCH)
  add_subdirectory(bench/upstream)
endif()
