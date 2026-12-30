# Convert an MSTS/RTS route into an openRTS project.
add_library(openrts_route_convert STATIC src/route_convert.cpp)
openrts_configure_target(openrts_route_convert)
target_link_libraries(openrts_route_convert PUBLIC openrts_project openrts_assets)

if(WIN32)
    # The primary Windows application is a standalone graphical window.
    # The CLI remains available for scripts and batch conversion.
    add_executable(openrts_route_convert_tool WIN32 src/gui.cpp)
    set_target_properties(openrts_route_convert_tool PROPERTIES OUTPUT_NAME openrts-route-convert)
    openrts_configure_target(openrts_route_convert_tool)
    target_compile_definitions(openrts_route_convert_tool PRIVATE OPENRTS_ROUTE_CONVERT_GUI=1)
    target_link_libraries(openrts_route_convert_tool PRIVATE openrts_route_convert openrts_formats openrts_imgui_gl glfw opengl32 shell32 ole32)

    add_executable(openrts_route_convert_cli src/main.cpp)
    set_target_properties(openrts_route_convert_cli PROPERTIES OUTPUT_NAME openrts-route-convert-cli)
    openrts_configure_target(openrts_route_convert_cli)
    target_link_libraries(openrts_route_convert_cli PRIVATE openrts_route_convert shell32)
else()
    add_executable(openrts_route_convert_tool src/main.cpp)
    set_target_properties(openrts_route_convert_tool PROPERTIES OUTPUT_NAME openrts-route-convert)
    openrts_configure_target(openrts_route_convert_tool)
    target_link_libraries(openrts_route_convert_tool PRIVATE openrts_route_convert)
endif()
