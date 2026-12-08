# The reflection (docs/scripting.md, "The reflection"): types described once,
# their values to JSON5 and back, a JSON5 tree as bytes (built scenes, undo).
add_library(openrts_reflect STATIC
    src/reflect.cpp
    src/binary.cpp)
openrts_configure_target(openrts_reflect)
target_link_libraries(openrts_reflect PUBLIC openrts_core glm::glm)
