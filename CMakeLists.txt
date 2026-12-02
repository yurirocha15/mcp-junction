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
# A forwarded call allocates a few hundred times, and mimalloc allocates and
# frees in fewer instructions than the C library. Sanitizers bring their own
# allocator, and on macOS the system allocator stays in place.
if(APPLE
   OR WIN32
   OR MCP_JUNCTION_SANITIZE
   OR MCP_JUNCTION_TSAN)
  set(_junction_mimalloc_default OFF)
else()
  set(_junction_mimalloc_default ON)
endif()
option(
  MCP_JUNCTION_MIMALLOC
  "Link the gateway program with mimalloc in place of the C library's allocator"
  ${_junction_mimalloc_default})
option(MCP_JUNCTION_BUILD_BENCH "Build the benchmark's upstream server" OFF)
option(MCP_JUNCTION_BENCH_STATIC
       "Link the benchmark's upstream server statically, C library included"
       OFF)
# The SDK commit the gateway builds against. MCP_JUNCTION_SDK_GIT_TAG overrides
# it, so a changed pin reaches existing build directories too.
set(_junction_sdk_pin "53db668347c1b59ec52125a16b128e35d3d3138e")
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

if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

# Verifies the JWT access tokens of auth.oauth. Only the headers are used: the
# library's own CMake project is not added, and its headers are system headers
# so the gateway's warning flags do not apply to them.
FetchContent_Declare(
  jwt-cpp
  URL https://github.com/Thalhammer/jwt-cpp/archive/refs/tags/v0.7.3.tar.gz
  URL_HASH
    SHA256=d24f49f05e18f283935f511af0f62f73a042d512123a1865a8ce929f56a52735
  SOURCE_SUBDIR include)
FetchContent_MakeAvailable(jwt-cpp)
add_library(junction-jwt INTERFACE)
target_include_directories(junction-jwt SYSTEM
                           INTERFACE "${jwt-cpp_SOURCE_DIR}/include")
target_compile_definitions(junction-jwt INTERFACE JWT_DISABLE_PICOJSON)
target_link_libraries(junction-jwt INTERFACE OpenSSL::Crypto)

if(MCP_JUNCTION_MIMALLOC)
  # The program links the object library, which overrides malloc, free and
  # operator new and delete. The static library is built as well: the object
  # library's copy step depends on it.
  set(MI_BUILD_SHARED
      OFF
      CACHE BOOL "" FORCE)
  set(MI_BUILD_OBJECT
      ON
      CACHE BOOL "" FORCE)
  set(MI_BUILD_TESTS
      OFF
      CACHE BOOL "" FORCE)
  # Arena memory is committed as it is used rather than when it is reserved.
  set(MI_EXTRA_CPPDEFS
      "MI_DEFAULT_ARENA_EAGER_COMMIT=0"
      CACHE STRING "" FORCE)
  FetchContent_Declare(
    mimalloc
    URL https://github.com/microsoft/mimalloc/archive/refs/tags/v3.7.1.tar.gz
    URL_HASH
      SHA256=8bc9f820eaf3dad3509d7930d80c40512bc51e04989641f892ee64c46b7ab0d8)
  FetchContent_MakeAvailable(mimalloc)
  find_package(Threads REQUIRED)
endif()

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
  src/client_oauth.cpp
  src/config.cpp
  src/gateway.cpp
  src/input_bridge.cpp
  src/log.cpp
  src/metrics.cpp
  src/naming.cpp
  src/progress_relay.cpp
  src/reload.cpp
  src/sanitize.cpp
  src/tls.cpp
  src/upstream.cpp
  src/uri_codec.cpp)
# The gateway passes on the sampling and roots questions of servers to the
# clients that declare them, which the SDK marks deprecated since revision
# 2026-07-28.
set_source_files_properties(
  src/input_bridge.cpp PROPERTIES COMPILE_DEFINITIONS
                                  MCP_DISABLE_DEPRECATION_ATTRIBUTES)
target_include_directories(
  mcp-junction-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src"
                           "${CMAKE_CURRENT_BINARY_DIR}/generated")
find_package(OpenSSL 3 REQUIRED)
target_link_libraries(
  mcp-junction-core
  PUBLIC mcp::sdk_static
  PRIVATE OpenSSL::Crypto junction-jwt)
if(MSVC)
  target_compile_options(mcp-junction-core PRIVATE /W4)
else()
  target_compile_options(mcp-junction-core PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(mcp-junction src/main.cpp)
target_link_libraries(mcp-junction PRIVATE mcp-junction-core)
if(MCP_JUNCTION_MIMALLOC)
  target_sources(mcp-junction PRIVATE $<TARGET_OBJECTS:mimalloc-obj>)
  target_include_directories(
    mcp-junction
    PRIVATE $<TARGET_PROPERTY:mimalloc-obj,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_definitions(mcp-junction PRIVATE MCP_JUNCTION_MIMALLOC=1)
  target_link_libraries(mcp-junction PRIVATE Threads::Threads)
endif()

include(GNUInstallDirs)
install(TARGETS mcp-junction RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if(MCP_JUNCTION_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(MCP_JUNCTION_BUILD_BENCH)
  add_subdirectory(bench/upstream)
endif()
