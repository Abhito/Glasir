# SPDX-License-Identifier: MIT
# Phase 0 spikes for the native renderer (D3D12 core spine + temporary D3D11
# island). A project of its own: nothing here is part of Glasir.exe, the
# add-ons or the release zip, and the root CMakeLists.txt does not see it.
#
#   cmake -S spikes -B build/spikes -G "Visual Studio 18 2026" -A x64 ^
#         [-DGLASIR_NGX_SDK_DIR=<folder with include\nvsdk_ngx*.h and lib\...>]
#   cmake --build build/spikes --config Release
#
# spike_ngx needs NVIDIA's NGX SDK headers and static library, which are
# NVIDIA's and never go into this repo: point GLASIR_NGX_SDK_DIR at a copy
# outside it (NVIDIA/DLSS on GitHub, `include` and `lib\Windows_x86_64`).
# Without it, spike_ngx is skipped.
cmake_minimum_required(VERSION 3.25)
project(GlasirSpikes LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The spikes build for 64-bit Windows only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Dynamic CRT: NVIDIA's NGX static library is built against it (nvsdk_ngx_d.lib).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

set(GLASIR_NGX_SDK_DIR "" CACHE PATH "NVIDIA NGX SDK (include\\ and lib\\Windows_x86_64\\), outside the repo")

function(spike target)
    add_executable(${target} ${ARGN})
    target_include_directories(${target} PRIVATE common ../src/common)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(${target} PRIVATE d3d12 d3d11 dxgi d3dcompiler windowscodecs ole32 user32 dwmapi)
endfunction()

spike(spike_presenter spike_presenter/main.cpp)
spike(spike_interop spike_interop/main.cpp)

if(GLASIR_NGX_SDK_DIR)
    find_library(GLASIR_NGX_LIB NAMES nvsdk_ngx_d nvsdk_ngx_s
        PATHS "${GLASIR_NGX_SDK_DIR}/lib/Windows_x86_64/x64" "${GLASIR_NGX_SDK_DIR}/lib/Windows_x86_64/x86_64"
              "${GLASIR_NGX_SDK_DIR}/lib/Windows_x86_64" NO_DEFAULT_PATH REQUIRED)
    spike(spike_ngx spike_ngx/main.cpp)
    target_include_directories(spike_ngx SYSTEM PRIVATE "${GLASIR_NGX_SDK_DIR}/include")
    target_link_libraries(spike_ngx PRIVATE "${GLASIR_NGX_LIB}" version advapi32)
    # The relay: its file must be named nvngx.dll (spike_ngx/ngx_relay.cpp says why). In a folder of its
    # own, since NGX's loader also looks for its core under that name beside the exe.
    add_library(spike_ngx_relay SHARED spike_ngx/ngx_relay.cpp)
    target_include_directories(spike_ngx_relay SYSTEM PRIVATE "${GLASIR_NGX_SDK_DIR}/include")
    target_compile_definitions(spike_ngx_relay PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    set_target_properties(spike_ngx_relay PROPERTIES OUTPUT_NAME nvngx
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/ngxhost")
    add_dependencies(spike_ngx spike_ngx_relay)
else()
    message(STATUS "GLASIR_NGX_SDK_DIR not set: spike_ngx is skipped")
endif()
