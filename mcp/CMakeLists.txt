# openrts_mcp: the editor's MCP server (docs/editor.md, "MCP"): the
# protocol (endpoint.cpp) and a small HTTP server on 127.0.0.1
# (http_server.cpp), without ImGui or the GPU.
add_library(openrts_mcp STATIC
    src/endpoint.cpp
    src/http_server.cpp)
openrts_configure_target(openrts_mcp)
target_link_libraries(openrts_mcp PUBLIC openrts_core)
if(WIN32)
    target_link_libraries(openrts_mcp PRIVATE ws2_32)
endif()
