add_executable(openrts_rtsdb_convert_cli src/main.cpp)
set_target_properties(openrts_rtsdb_convert_cli PROPERTIES OUTPUT_NAME openrts-rtsdb-convert-cli)
openrts_configure_target(openrts_rtsdb_convert_cli)
target_link_libraries(openrts_rtsdb_convert_cli PRIVATE openrts_formats openrts_core)

# Both user-facing RTSDB tools are graphical Windows applications. The
# converter window shares the same loss-preserving editor and validation UI;
# the CLI remains available for scripts and unattended conversion.
if(WIN32 AND TARGET openrts_imgui_gl AND TARGET glfw)
    add_executable(openrts_rtsdb_convert WIN32 src/editor.cpp)
    set_target_properties(openrts_rtsdb_convert PROPERTIES OUTPUT_NAME openrts-rtsdb-convert)
    openrts_configure_target(openrts_rtsdb_convert)
    target_link_libraries(openrts_rtsdb_convert PRIVATE
        openrts_formats openrts_core openrts_imgui_gl glfw opengl32 shell32 ole32)

    add_executable(openrts_rtsdb_editor WIN32 src/editor.cpp)
    set_target_properties(openrts_rtsdb_editor PROPERTIES OUTPUT_NAME openrts-rtsdb-editor)
    openrts_configure_target(openrts_rtsdb_editor)
    target_link_libraries(openrts_rtsdb_editor PRIVATE
        openrts_formats openrts_core openrts_imgui_gl glfw opengl32 shell32 ole32)
endif()
