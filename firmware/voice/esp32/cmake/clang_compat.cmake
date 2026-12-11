# Compile corrected copies without editing the SDK or the managed component cache.
function(voice_clang_replace_source component relative old new)
    idf_component_get_property(target "${component}" COMPONENT_LIB)
    if(ARGC GREATER 4)
        set(directory "${ARGV4}")
    else()
        idf_component_get_property(directory "${component}" COMPONENT_DIR)
    endif()
    set(source "${directory}/${relative}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" original)
    string(REPLACE "${old}" "${new}" corrected "${original}")
    if(corrected STREQUAL original)
        return()
    endif()

    get_target_property(sources "${target}" SOURCES)
    list(FIND sources "${source}" source_index)
    if(source_index EQUAL -1)
        message(FATAL_ERROR "Could not find ${relative} on the ${component} target")
    endif()
    set(output "${CMAKE_BINARY_DIR}/clang_compat/${component}/${relative}")
    file(GENERATE OUTPUT "${output}" CONTENT "${corrected}")
    list(REMOVE_AT sources ${source_index})
    list(INSERT sources ${source_index} "${output}")
    set_property(TARGET "${target}" PROPERTY SOURCES "${sources}")
endfunction()

function(voice_clang_remove_compile_option target option)
    get_target_property(options "${target}" COMPILE_OPTIONS)
    if(option IN_LIST options)
        list(REMOVE_ITEM options "${option}")
        set_property(TARGET "${target}" PROPERTY COMPILE_OPTIONS "${options}")
    endif()
endfunction()

# ESP-IDF 6.1.1 prints two uint32_t sleep counters as signed long.
voice_clang_replace_source(esp_pm pm_impl.c
    [=[light_sleep_counts:%ld  light_sleep_reject_counts:%ld\n]=]
    [=[light_sleep_counts:%" PRIu32 "  light_sleep_reject_counts:%" PRIu32 "\n]=])

# Keep the 4 KiB reserve out of Xtensa immediate folding in the fetch budget.
voice_clang_replace_source(main image_fetch.c
    "#define FETCH_RESERVE_BYTES (4 * 1024)"
    [=[static inline size_t fetch_reserve_bytes(void) {
    size_t bytes = 4 * 1024;
    __asm__ volatile("" : "+r"(bytes));
    return bytes;
}
#define FETCH_RESERVE_BYTES fetch_reserve_bytes()]=])

# ESP-DL is a managed dependency of ESP-SR. Its headers use infinities as
# sentinels, so retain their semantics even when the package enables fast-math.
idf_build_get_property(voice_clang_components BUILD_COMPONENTS)
if("espressif__esp-dl" IN_LIST voice_clang_components)
    idf_component_get_property(dl_target espressif__esp-dl COMPONENT_LIB)
    voice_clang_remove_compile_option("${dl_target}" "-Wno-error=format=-Wno-format")
    voice_clang_remove_compile_option("${dl_target}" "-Wno-stringop-overflow")
    target_compile_options("${dl_target}" PRIVATE
        -fno-finite-math-only
        -Wno-error=format
        -Wno-error=vla-cxx-extension
        -Wno-string-plus-int
        -Wno-missing-braces
        -Wno-inconsistent-missing-override)
    # A BMP row aligned to four bytes requires at most three padding bytes.
    voice_clang_replace_source(espressif__esp-dl vision/image/dl_image_bmp.cpp
        "uint8_t padding[row_stride_padded - row_stride]{};"
        "uint8_t padding[3]{};")
endif()

if("esphome__micro-opus" IN_LIST voice_clang_components)
    idf_component_get_property(opus_target esphome__micro-opus COMPONENT_LIB)
    # This warning name is GCC-specific. Keep Opus's optimized build flags.
    voice_clang_remove_compile_option("${opus_target}" "-Wno-error=maybe-uninitialized")

    # ESP Clang 21.1.3 cannot select the folded Xtensa immediates 8192 and
    # -32768 in these paths. Keep the input values in registers so the
    # arithmetic is unchanged and the rest of Opus still builds at -O2.
    get_target_property(opus_build_directory "${opus_target}" BINARY_DIR)
    set(opus_staged "${opus_build_directory}/opus-staged")
    voice_clang_replace_source(esphome__micro-opus celt/celt_decoder.c
        "decode_buffer_size = QEXT_SCALE(DECODE_BUFFER_SIZE);"
        [=[decode_buffer_size = QEXT_SCALE(DECODE_BUFFER_SIZE);
   __asm__ volatile("" : "+r"(decode_buffer_size));]=]
        "${opus_staged}")
    voice_clang_replace_source(esphome__micro-opus silk/VAD.c
        "psEncC->input_tilt_Q15 = silk_LSHIFT( silk_sigm_Q15( input_tilt ) - 16384, 1 );"
        [=[opus_int32 tilt_bias_Q15 = 16384;
    __asm__ volatile("" : "+r"(tilt_bias_Q15));
    psEncC->input_tilt_Q15 = silk_LSHIFT( silk_sigm_Q15( input_tilt ) - tilt_bias_Q15, 1 );]=]
        "${opus_staged}")
endif()
