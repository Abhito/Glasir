# SPDX-License-Identifier: MIT
# The native engine (engine.backend = native): Glasir's own Direct3D 12
# presenter, render thread, scaling, frame generation (fg_interp on a
# Direct3D 11 island), menu, sound and IPC, in Glasir.exe (native.h).

set(_shader_dir "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${_shader_dir}")
set(_headers)
# file|profile|entry|variable|header: the picture's conversion and present
# passes, the scaler's (Lanczos, FSR 1's EASU and RCAS), and the overlay's
# composite pass as the classic menu has it (src/overlay/composite.hlsl).
foreach(_item IN ITEMS
        "present.hlsl|vs_5_0|VSMain|g_native_present_vs|native_present_vs.h"
        "present.hlsl|ps_5_0|PSConvert|g_native_convert_ps|native_convert_ps.h"
        "present.hlsl|ps_5_0|PSPresent|g_native_present_ps|native_present_ps.h"
        "scale.hlsl|vs_5_0|VSMain|g_native_scale_vs|native_scale_vs.h"
        "scale.hlsl|ps_5_0|PSLanczos|g_native_lanczos_ps|native_lanczos_ps.h"
        "scale.hlsl|ps_5_0|PSEasu|g_native_easu_ps|native_easu_ps.h"
        "scale.hlsl|ps_5_0|PSRcas|g_native_rcas_ps|native_rcas_ps.h"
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
    d3d11_island.cpp
    engine.cpp
    fg_interp_stage.cpp
    ipc_server.cpp
    native_menu.cpp
    presenter.cpp
    renderer.cpp
    scaler_d3d12.cpp
    test_stage.cpp
    # The screenshot's conversion and files, as the classic menu saves them.
    ../overlay/screenshot.cpp)
glasir_component(glasir_native)
add_dependencies(glasir_native glasir_native_shaders)
target_include_directories(glasir_native
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    PRIVATE "${_shader_dir}" "${PROJECT_SOURCE_DIR}/src/overlay")
target_link_libraries(glasir_native
    PUBLIC glasir_capture
    PRIVATE glasir_common glasir_audio_engine glasir_imgui_dx12
            # src/framegen/fg_interp.h (MPL-2.0) and its shaders, used as they are.
            glasir_framegen_interp
            d3d12 dxgi d3d11 avrt ole32 windowscodecs user32)
