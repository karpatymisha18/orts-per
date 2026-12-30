add_executable(openrts_rtsdb_convert src/main.cpp)
set_target_properties(openrts_rtsdb_convert PROPERTIES OUTPUT_NAME openrts-rtsdb-convert-cli)
openrts_configure_target(openrts_rtsdb_convert)
target_link_libraries(openrts_rtsdb_convert PRIVATE openrts_formats openrts_core)

# A graphical editor/converter for inspecting and rebuilding RTSDB signal units.
# Reuses the standalone GLFW/ImGui targets created by nab-editor on Windows.
if(WIN32 AND TARGET openrts_imgui_gl AND TARGET glfw)
    add_executable(openrts_rtsdb_editor WIN32 src/editor.cpp)
    set_target_properties(openrts_rtsdb_editor PROPERTIES OUTPUT_NAME openrts-rtsdb-editor)
    openrts_configure_target(openrts_rtsdb_editor)
    target_link_libraries(openrts_rtsdb_editor PRIVATE
        openrts_formats openrts_core openrts_simulation openrts_signalling_route
        openrts_diagram_ui openrts_text openrts_imgui_gl glfw opengl32 shell32 ole32)

    # The converter's primary Windows executable is graphical. Keep the
    # signal editor as a separately named tool; both share the same UI and
    # the server-built route topology.
    add_executable(openrts_rtsdb_convert_gui WIN32 src/editor.cpp)
    set_target_properties(openrts_rtsdb_convert_gui PROPERTIES OUTPUT_NAME openrts-rtsdb-convert)
    openrts_configure_target(openrts_rtsdb_convert_gui)
    target_link_libraries(openrts_rtsdb_convert_gui PRIVATE
        openrts_formats openrts_core openrts_simulation openrts_signalling_route
        openrts_diagram_ui openrts_text openrts_imgui_gl glfw opengl32 shell32 ole32)
endif()
