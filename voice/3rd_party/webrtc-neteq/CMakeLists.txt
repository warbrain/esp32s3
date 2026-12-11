add_library(voice_webrtc_neteq STATIC
    api/neteq/tick_timer.cc
    modules/audio_coding/neteq/histogram.cc
    modules/audio_coding/neteq/reorder_optimizer.cc
    modules/audio_coding/neteq/underrun_optimizer.cc)
target_include_directories(voice_webrtc_neteq SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
if(MSVC)
    # Preserve the pinned histogram's bounded fixed-point conversions.
    set_source_files_properties(modules/audio_coding/neteq/histogram.cc
        PROPERTIES COMPILE_OPTIONS "/wd4244;/wd4267")
endif()
