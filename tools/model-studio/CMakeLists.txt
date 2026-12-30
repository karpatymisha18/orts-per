# Shared model import/export implementation, used by both GUI and CLI.
add_library(openrts_model_studio_lib
    ../zds-convert/src/model_studio.cpp
    ../zds-convert/src/omsi_import.cpp
    ../zds-convert/src/msts_text.cpp
    ../zds-convert/src/shape_writer.cpp)
openrts_configure_target(openrts_model_studio_lib)
target_link_libraries(openrts_model_studio_lib PUBLIC
    openrts_assets openrts_formats openrts_core glm::glm ZLIB::ZLIB)

# CLI remains useful for batch conversion and automation.
add_executable(openrts_model_studio_cli ../zds-convert/src/model_main.cpp)
set_target_properties(openrts_model_studio_cli PROPERTIES OUTPUT_NAME openrts-model-studio-cli)
openrts_configure_target(openrts_model_studio_cli)
target_link_libraries(openrts_model_studio_cli PRIVATE openrts_model_studio_lib)
if(WIN32)
    target_link_libraries(openrts_model_studio_cli PRIVATE shell32)
endif()

# Standalone graphical Model Studio on Windows.
if(WIN32 AND TARGET openrts_imgui_gl AND TARGET glfw)
    add_executable(openrts_model_studio WIN32 src/gui.cpp)
    set_target_properties(openrts_model_studio PROPERTIES OUTPUT_NAME openrts-model-studio)
    openrts_configure_target(openrts_model_studio)
    target_link_libraries(openrts_model_studio PRIVATE
        openrts_model_studio_lib openrts_imgui_gl glfw opengl32 shell32 ole32 comdlg32)
endif()
