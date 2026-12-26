add_executable(openrts_nab_editor src/main.cpp)
set_target_properties(openrts_nab_editor PROPERTIES OUTPUT_NAME openrts-nab-editor)
openrts_configure_target(openrts_nab_editor)
target_link_libraries(openrts_nab_editor PRIVATE openrts_signalling_route openrts_simulation openrts_formats openrts_core openrts_text)

# The route editor is a standalone graphical program on Windows. It uses the
# same GLFW/ImGui OpenGL backend as openrts-tape (no WebGPU runtime required).
if(WIN32 AND TARGET openrts_imgui_gl)
    target_compile_definitions(openrts_nab_editor PRIVATE OPENRTS_NAB_EDITOR_GUI=1)
    target_link_libraries(openrts_nab_editor PRIVATE openrts_imgui_gl glfw opengl32 shell32 ole32)
endif()
