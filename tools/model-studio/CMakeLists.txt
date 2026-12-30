# OpenRTS Model Studio: OMSI 2 O3D/SCO/CFG and glTF/GLB -> the existing MSTS
# shape writer. Kept separate from the ZDS route converter executable.
add_executable(openrts_model_studio
    ../zds-convert/src/model_main.cpp
    ../zds-convert/src/model_studio.cpp
    ../zds-convert/src/omsi_import.cpp
    ../zds-convert/src/msts_text.cpp
    ../zds-convert/src/shape_writer.cpp)
set_target_properties(openrts_model_studio PROPERTIES OUTPUT_NAME openrts-model-studio-cli)
openrts_configure_target(openrts_model_studio)
target_link_libraries(openrts_model_studio PRIVATE
    openrts_assets openrts_formats openrts_core glm::glm ZLIB::ZLIB)
if(WIN32)
    target_link_libraries(openrts_model_studio PRIVATE shell32)

    if(TARGET openrts_imgui_gl AND TARGET glfw)
        add_executable(openrts_model_studio_gui WIN32
            ../zds-convert/src/model_gui.cpp
            ../zds-convert/src/model_studio.cpp
            ../zds-convert/src/omsi_import.cpp
            ../zds-convert/src/msts_text.cpp
            ../zds-convert/src/shape_writer.cpp)
        set_target_properties(openrts_model_studio_gui PROPERTIES OUTPUT_NAME openrts-model-studio)
        openrts_configure_target(openrts_model_studio_gui)
        target_link_libraries(openrts_model_studio_gui PRIVATE
            openrts_assets openrts_formats openrts_core glm::glm ZLIB::ZLIB
            openrts_imgui_gl glfw opengl32 shell32 ole32 comdlg32)
    endif()
endif()
