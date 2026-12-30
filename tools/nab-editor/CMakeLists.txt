add_executable(openrts_nab_editor src/main.cpp)
set_target_properties(openrts_nab_editor PROPERTIES OUTPUT_NAME openrts-nab-editor WIN32_EXECUTABLE TRUE)
openrts_configure_target(openrts_nab_editor)
target_link_libraries(openrts_nab_editor PRIVATE openrts_signalling_route openrts_simulation openrts_formats openrts_core openrts_text)

# The НАБ/АБ route editor is always a standalone graphical Windows program.
# It must not silently fall back to the old console editor when the game
# viewer or WebGPU is disabled. Reuse the viewer's GLFW/ImGui targets when
# they exist; otherwise build a small OpenGL-only ImGui stack for this tool.
if(WIN32)
    include(FetchContent)

    if(NOT TARGET glfw)
        FetchContent_Declare(openrts_nab_glfw_src
            GIT_REPOSITORY https://github.com/glfw/glfw.git
            GIT_TAG 3.4
            GIT_SHALLOW TRUE)
        set(GLFW_BUILD_DOCS OFF CACHE BOOL "Disable GLFW docs" FORCE)
        set(GLFW_BUILD_TESTS OFF CACHE BOOL "Disable GLFW tests" FORCE)
        set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "Disable GLFW examples" FORCE)
        set(GLFW_INSTALL OFF CACHE BOOL "Disable GLFW install rules" FORCE)
        FetchContent_MakeAvailable(openrts_nab_glfw_src)
        if(TARGET openrts_nab_glfw_src)
            add_library(glfw ALIAS openrts_nab_glfw_src)
        endif()
    endif()

    if(NOT TARGET openrts_imgui_gl)
        FetchContent_Declare(openrts_nab_imgui_src
            GIT_REPOSITORY https://github.com/ocornut/imgui.git
            GIT_TAG v1.91.9b-docking
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(openrts_nab_imgui_src)

        add_library(openrts_nab_imgui STATIC
            "${openrts_nab_imgui_src_SOURCE_DIR}/imgui.cpp"
            "${openrts_nab_imgui_src_SOURCE_DIR}/imgui_draw.cpp"
            "${openrts_nab_imgui_src_SOURCE_DIR}/imgui_tables.cpp"
            "${openrts_nab_imgui_src_SOURCE_DIR}/imgui_widgets.cpp"
            "${openrts_nab_imgui_src_SOURCE_DIR}/backends/imgui_impl_glfw.cpp")
        target_compile_features(openrts_nab_imgui PUBLIC cxx_std_20)
        target_include_directories(openrts_nab_imgui SYSTEM PUBLIC
            "${openrts_nab_imgui_src_SOURCE_DIR}"
            "${openrts_nab_imgui_src_SOURCE_DIR}/backends")
        target_link_libraries(openrts_nab_imgui PUBLIC glfw)

        add_library(openrts_imgui_gl STATIC
            "${openrts_nab_imgui_src_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp")
        target_include_directories(openrts_imgui_gl SYSTEM PUBLIC
            "${openrts_nab_imgui_src_SOURCE_DIR}"
            "${openrts_nab_imgui_src_SOURCE_DIR}/backends")
        target_link_libraries(openrts_imgui_gl PUBLIC openrts_nab_imgui opengl32)
    endif()

    target_compile_definitions(openrts_nab_editor PRIVATE OPENRTS_NAB_EDITOR_GUI=1)
    target_link_libraries(openrts_nab_editor PRIVATE openrts_imgui_gl openrts_diagram_ui glfw opengl32 shell32 ole32)
endif()
