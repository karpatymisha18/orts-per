# The example native module "hello" (docs/mods-api.md, "Native modules").
# On its own:  cmake -S . -B build && cmake --build build --config Release
# openRTS builds it with its tests too (tests/CMakeLists.txt).
cmake_minimum_required(VERSION 3.20)
project(openrts_native_hello C)

add_library(openrts_native_hello MODULE hello.c)
# sdk/native/openrts_luau.h: the only header a module needs.
target_include_directories(openrts_native_hello PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set_target_properties(openrts_native_hello PROPERTIES C_STANDARD 99 PREFIX "")
# Keep the SDK sample self-contained: the test host must not accidentally
# resolve a different VCRUNTIME140.dll from its working directory or PATH.
if(MSVC)
    set_property(TARGET openrts_native_hello PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
# A native module is an independently loaded C ABI boundary. Link the MSVC
# CRT statically so LoadLibrary does not have to resolve a second copy of
# VCRUNTIME140.dll from the runner's PATH (which may be the wrong bitness).
# The module does not exchange CRT-owned allocations with the host.
if(MSVC)
    set_property(TARGET openrts_native_hello PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
# The file's name is the module's with the platform: hello.win64.dll.
if(WIN32)
    set_target_properties(openrts_native_hello PROPERTIES OUTPUT_NAME "hello.win64" SUFFIX ".dll")
elseif(APPLE)
    set_target_properties(openrts_native_hello PROPERTIES OUTPUT_NAME "hello.macos" SUFFIX ".dylib")
else()
    set_target_properties(openrts_native_hello PROPERTIES OUTPUT_NAME "hello.linux64" SUFFIX ".so")
endif()
