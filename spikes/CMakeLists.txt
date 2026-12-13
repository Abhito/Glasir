# SPDX-License-Identifier: MIT
# Phase 0 spikes for the native renderer (D3D12 core spine + temporary D3D11
# island). A project of its own: nothing here is part of Glasir.exe, the
# add-ons or the release zip, and the root CMakeLists.txt does not see it.
#
#   cmake -S spikes -B build/spikes -G "Visual Studio 18 2026" -A x64
#   cmake --build build/spikes --config Release
#
# spike_ngx needs no NVIDIA SDK since phase 3: it uses src/native/ngx_abi.h
# (Glasir's own declarations) and the relay src/native/ngx_relay.cpp.
cmake_minimum_required(VERSION 3.25)
project(GlasirSpikes LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The spikes build for 64-bit Windows only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

function(spike target)
    add_executable(${target} ${ARGN})
    target_include_directories(${target} PRIVATE common ../src/common)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(${target} PRIVATE d3d12 d3d11 dxgi d3dcompiler windowscodecs ole32 user32 dwmapi)
endfunction()

spike(spike_presenter spike_presenter/main.cpp)
spike(spike_interop spike_interop/main.cpp)

spike(spike_ngx spike_ngx/main.cpp)
target_include_directories(spike_ngx PRIVATE ../src/native)
# The relay: its file must be named nvngx.dll (src/native/ngx_relay.cpp says why). In a folder of its
# own, since NGX's loader also looks for its core under that name beside the exe.
add_library(spike_ngx_relay SHARED ../src/native/ngx_relay.cpp)
target_include_directories(spike_ngx_relay PRIVATE ../src/native)
target_compile_definitions(spike_ngx_relay PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
set_target_properties(spike_ngx_relay PROPERTIES OUTPUT_NAME nvngx
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/ngxhost")
add_dependencies(spike_ngx spike_ngx_relay)
