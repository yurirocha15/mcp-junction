add_executable(junction-bench-upstream bench_upstream.cpp)
target_link_libraries(junction-bench-upstream PRIVATE mcp::sdk_static)
if(NOT MSVC)
  target_compile_options(junction-bench-upstream PRIVATE -Wall -Wextra
                                                         -Wpedantic)
endif()
# A static program runs in any gateway's image, whatever libraries the image
# has, so the gateways can launch it as a local server.
if(MCP_JUNCTION_BENCH_STATIC)
  target_link_options(junction-bench-upstream PRIVATE -static)
endif()
