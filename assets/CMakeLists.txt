add_library(openrts_assets STATIC
    src/assets.cpp
    src/container.cpp
    src/content_resolver.cpp
    src/model.cpp
    src/model_loader.cpp
    src/msts_shape_import.cpp
    src/texture.cpp)
openrts_configure_target(openrts_assets)
target_link_libraries(openrts_assets PUBLIC openrts_core openrts_formats)
