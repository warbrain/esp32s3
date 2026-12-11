# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0

# Adapted from the Muse upstream fix for esp_lvgl_adapter 0.6.4.
function(voice_lvgl_adapter_fix_text source result)
    set(before1 [=[
    s_ctx.pause_ack = false;
    s_ctx.paused = true;
]=])
    set(after1 [=[
    s_ctx.pause_ack = false;
    /* Drain the stale acknowledgement before the worker can post a new one. */
    if (s_ctx.pause_done_sem) {
        xSemaphoreTake(s_ctx.pause_done_sem, 0);
    }
    s_ctx.paused = true;
]=])
    set(before2 [=[
    xSemaphoreTake(s_ctx.pause_done_sem, 0); /* clear pending */
]=])
    set(after2 "")
    set(before3 [=[
    if (xSemaphoreTake(s_ctx.pause_done_sem, ticks) != pdTRUE) {
        s_ctx.paused = false;
        return ESP_ERR_TIMEOUT;
    }
]=])
    set(after3 [=[
    if (xSemaphoreTake(s_ctx.pause_done_sem, ticks) != pdTRUE) {
        s_ctx.paused = false;
        /* The worker may already be waiting in its paused loop. */
        xTaskNotifyGive(s_ctx.task);
        return ESP_ERR_TIMEOUT;
    }
]=])
    foreach(edit RANGE 1 3)
        string(FIND "${source}" "${before${edit}}" first)
        string(FIND "${source}" "${before${edit}}" last REVERSE)
        if(first EQUAL -1 OR NOT first EQUAL last)
            message(FATAL_ERROR "LVGL pause patch ${edit} does not match esp_lvgl_adapter 0.6.4 exactly once")
        endif()
        string(REPLACE "${before${edit}}" "${after${edit}}" source "${source}")
    endforeach()
    set("${result}" "${source}" PARENT_SCOPE)
endfunction()

function(voice_lvgl_adapter_fix)
    idf_build_get_property(components BUILD_COMPONENTS)
    set(component "")
    foreach(candidate espressif__esp_lvgl_adapter esp_lvgl_adapter)
        if(candidate IN_LIST components)
            set(component "${candidate}")
            break()
        endif()
    endforeach()
    if(NOT component)
        return()
    endif()

    idf_component_get_property(target "${component}" COMPONENT_LIB)
    idf_component_get_property(directory "${component}" COMPONENT_DIR)
    set(manifest "${directory}/idf_component.yml")
    if(EXISTS "${manifest}")
        file(STRINGS "${manifest}" version REGEX "^version:")
        if(NOT version MATCHES "^version:[ \t]*[\"']?0[.]6[.]4[\"']?[ \t]*$")
            message(FATAL_ERROR "The LVGL pause patch requires esp_lvgl_adapter 0.6.4, found '${version}'")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manifest}")
    endif()

    # Compile a build-local copy. The component manager still sees its original files.
    set(original "${directory}/src/adapter/esp_lv_adapter.c")
    set(corrected "${CMAKE_BINARY_DIR}/esp_lvgl_adapter_fix/esp_lv_adapter.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${original}")
    file(READ "${original}" source)
    voice_lvgl_adapter_fix_text("${source}" source)
    file(GENERATE OUTPUT "${corrected}" CONTENT "${source}")

    get_target_property(sources "${target}" SOURCES)
    list(FIND sources "${original}" source_index)
    if(source_index EQUAL -1)
        message(FATAL_ERROR "Could not find esp_lv_adapter.c on the ${component} target")
    endif()
    list(REMOVE_AT sources ${source_index})
    list(INSERT sources ${source_index} "${corrected}")
    set_property(TARGET "${target}" PROPERTY SOURCES "${sources}")
endfunction()

if(NOT CMAKE_SCRIPT_MODE_FILE)
    voice_lvgl_adapter_fix()
endif()
