# SPDX-License-Identifier: MIT
# The card's sound: the WASAPI stream (glasir_audio_engine), shared by
# glasir_audio.dll (the classic engine: an mpv C plugin, in mpv's process)
# and the native engine (src/native, in Glasir.exe).

add_library(glasir_audio_engine STATIC audio_engine.cpp)
glasir_component(glasir_audio_engine)
target_include_directories(glasir_audio_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(glasir_audio_engine PUBLIC ole32 avrt)

add_library(glasir_audio SHARED glasir_audio.cpp)
glasir_component(glasir_audio)
target_link_libraries(glasir_audio PRIVATE glasir_audio_engine glasir_mpv_client)
install(TARGETS glasir_audio RUNTIME DESTINATION engine/portable_config/scripts)
