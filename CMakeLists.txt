# Fable III Recompiled: native PC build (own runtime and Direct3D 11 renderer, no emulator).
# The recompiled game code (generated/) is made on the player's PC from their own default.xex by the ReXGlue
# codegen tool (rexglue codegen fable_3_manifest.toml); nothing from the game is in this repository.
cmake_minimum_required(VERSION 3.25)
project(fable3_native LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(EXISTS "${CMAKE_SOURCE_DIR}/generated/default/fable_3_init.cpp")
  set(GEN "${CMAKE_SOURCE_DIR}/generated/default")   # codegen output (out_directory_path in the manifest)
else()
  set(GEN "${CMAKE_SOURCE_DIR}/generated")
endif()
if(NOT EXISTS "${GEN}/fable_3_init.cpp")
  message(FATAL_ERROR "No generated code: run 'rexglue codegen fable_3_manifest.toml' first (see README).")
endif()
file(GLOB GEN_SRC CONFIGURE_DEPENDS "${GEN}/fable_3_recomp.*.cpp")
file(GLOB NX_SRC CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.cpp" "${CMAKE_SOURCE_DIR}/src/*/*.cpp")
add_executable(fable3 ${GEN_SRC} "${GEN}/fable_3_init.cpp" ${NX_SRC})
target_include_directories(fable3 PRIVATE include thirdparty/simde "${GEN}")
target_compile_definitions(fable3 PRIVATE REX_PLATFORM_WIN32=1 NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(fable3 PRIVATE -O2 -w -fno-strict-aliasing -msse4.1 -mavx2 -mfma)
target_precompile_headers(fable3 PRIVATE "${GEN}/fable_3_pch.h")
target_link_libraries(fable3 PRIVATE synchronization bcrypt d3d11 d3d12 dxgi d3dcompiler psapi)
target_include_directories(fable3 PRIVATE thirdparty/fidelityfx/api/include thirdparty/fidelityfx/upscalers/include thirdparty/xess/inc)
include(thirdparty/ffmpeg.cmake)
target_sources(fable3 PRIVATE $<TARGET_OBJECTS:nx_avutil> $<TARGET_OBJECTS:nx_avcodec>)
target_include_directories(fable3 PRIVATE thirdparty/FFmpeg)
target_link_libraries(fable3 PRIVATE xaudio2 ole32)
# AMD FSR 3.1 and Intel XeSS runtimes (loaded at run time from the exe's folder; licenses in thirdparty/).
add_custom_command(TARGET fable3 POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_SOURCE_DIR}/thirdparty/fidelityfx/bin/amd_fidelityfx_loader_dx12.dll"
    "${CMAKE_SOURCE_DIR}/thirdparty/fidelityfx/bin/amd_fidelityfx_upscaler_dx12.dll"
    "${CMAKE_SOURCE_DIR}/thirdparty/xess/bin/libxess.dll"
    "$<TARGET_FILE_DIR:fable3>")
