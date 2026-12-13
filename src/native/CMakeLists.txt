# SPDX-License-Identifier: MIT
# The native engine (engine.backend = native): Glasir's own Direct3D 12
# presenter, menu, sound and IPC, in Glasir.exe (native.h).

set(_shader_dir "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${_shader_dir}")
set(_headers)
# file|profile|entry|variable|header: the picture pass, and the overlay's
# composite pass as the classic menu has it (src/overlay/composite.hlsl).
foreach(_item IN ITEMS
        "present.hlsl|vs_5_0|VSMain|g_native_present_vs|native_present_vs.h"
        "present.hlsl|ps_5_0|PSMain|g_native_present_ps|native_present_ps.h"
        "../overlay/composite.hlsl|vs_5_0|VSMain|g_native_composite_vs|native_composite_vs.h"
        "../overlay/composite.hlsl|ps_5_0|PSMain|g_native_composite_ps|native_composite_ps.h")
    string(REPLACE "|" ";" _s "${_item}")
    list(GET _s 0 _file)
    list(GET _s 1 _profile)
    list(GET _s 2 _entry)
    list(GET _s 3 _variable)
    list(GET _s 4 _header)
    get_filename_component(_source "${CMAKE_CURRENT_SOURCE_DIR}/${_file}" ABSOLUTE)
    add_custom_command(
        OUTPUT "${_shader_dir}/${_header}"
        COMMAND "${GLASIR_FXC}" /nologo /T ${_profile} /E ${_entry} /O3 /Vn ${_variable}
                /Fh "${_shader_dir}/${_header}" "${_source}"
        DEPENDS "${_source}"
        COMMENT "fxc ${_file} ${_entry}"
        VERBATIM)
    list(APPEND _headers "${_shader_dir}/${_header}")
endforeach()
add_custom_target(glasir_native_shaders DEPENDS ${_headers})

add_library(glasir_native STATIC
    engine.cpp
    ipc_server.cpp
    native_menu.cpp
    presenter.cpp
    # The screenshot's conversion and files, as the classic menu saves them.
    ../overlay/screenshot.cpp)
glasir_component(glasir_native)
add_dependencies(glasir_native glasir_native_shaders)
target_include_directories(glasir_native
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    PRIVATE "${_shader_dir}" "${PROJECT_SOURCE_DIR}/src/overlay")
target_link_libraries(glasir_native
    PUBLIC glasir_capture
    PRIVATE glasir_common glasir_audio_engine glasir_imgui_dx12 d3d12 dxgi d3d11 ole32 windowscodecs user32)
