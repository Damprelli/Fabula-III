# Fable III - ReXGlue recompiled project
#
# SDK boilerplate lives in generated/rexglue.cmake, written by `rexglue codegen`
# (build.cmd runs it first). Game files are never part of this repository.

cmake_minimum_required(VERSION 3.25)
project(fable_3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

set(FABLE3_SOURCES
    src/main.cpp
    src/frame_pacing.cpp
    src/timer_resolution.cpp
    src/crash_handler.cpp
    src/lightmap_stream_sync.cpp
    src/world_slot_guard.cpp
)

if(WIN32)
    add_executable(fable_3 WIN32 ${FABLE3_SOURCES})
else()
    add_executable(fable_3 ${FABLE3_SOURCES})
endif()

rexglue_setup_target(fable_3)

# Runtime settings and the Xenos GPU plugin next to the exe. The plugin is
# loaded at run time (--gpu_plugin=xenos), so nothing links it; copy it from
# the staged SDK (<sdk>/bin, three levels above rexglue_DIR = <sdk>/lib/cmake/rexglue).
get_filename_component(FABLE3_SDK_BIN "${rexglue_DIR}/../../../bin" ABSOLUTE)
add_custom_command(TARGET fable_3 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/fable_3.toml" "$<TARGET_FILE_DIR:fable_3>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FABLE3_SDK_BIN}/rexgpu-xenos.dll" "$<TARGET_FILE_DIR:fable_3>"
    COMMENT "Staging fable_3.toml and rexgpu-xenos.dll")
