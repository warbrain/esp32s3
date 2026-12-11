idf_build_get_property(voice_switch_enabled VOICE_AUDIO_SWITCH_PROFILE)
if(NOT voice_switch_enabled)
    idf_component_register()
    return()
endif()

idf_component_register(SRCS "voice_switch_profile.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_trace esp_timer
                       WHOLE_ARCHIVE TRUE)

if(CMAKE_BUILD_EARLY_EXPANSION)
    return()
endif()

if(CONFIG_FREERTOS_SMP OR NOT CONFIG_ESP_TRACE_LIB_EXTERNAL OR NOT CONFIG_ESP_TRACE_TRANSPORT_NONE OR
   NOT CONFIG_ESP_TIMER_IN_IRAM)
    message(FATAL_ERROR "Voice switch profiling requires IDF FreeRTOS, a transportless external encoder and an IRAM timer")
endif()

# The ESP-IDF FreeRTOS trace shim loads this private header in kernel sources.
idf_component_get_property(freertos_lib freertos COMPONENT_LIB)
target_include_directories(${freertos_lib} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/private_include")
