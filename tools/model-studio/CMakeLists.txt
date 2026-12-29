# The first OpenRTS Model Studio backend: glTF/GLB -> the existing MSTS
# shape writer. Kept separate from the ZDS route converter executable.
add_executable(openrts_model_studio
    src/model_main.cpp
    src/model_studio.cpp
    src/msts_text.cpp
    src/shape_writer.cpp)
set_target_properties(openrts_model_studio PROPERTIES OUTPUT_NAME openrts-model-studio)
openrts_configure_target(openrts_model_studio)
target_link_libraries(openrts_model_studio PRIVATE
    openrts_assets openrts_formats openrts_core glm::glm ZLIB::ZLIB)
if(WIN32)
    target_link_libraries(openrts_model_studio PRIVATE shell32)
endif()
