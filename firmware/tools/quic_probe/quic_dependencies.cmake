function(voice_select_ngtcp2_source deps)
    set(version "1.26.0")
    get_filename_component(source "${deps}/ngtcp2-${version}" ABSOLUTE)
    if(DEFINED QUIC_NGTCP2_ROOT AND NOT QUIC_NGTCP2_ROOT STREQUAL "")
        get_filename_component(cached_source "${QUIC_NGTCP2_ROOT}" ABSOLUTE)
        get_filename_component(previous_source
            "${deps}/ngtcp2-7dd482f949f145632c482d01af2184954b471795" ABSOLUTE)
        # Migrate the former default in existing build trees. Keep custom roots.
        if(NOT cached_source STREQUAL previous_source)
            set(source "${cached_source}")
        endif()
    endif()
    set(QUIC_NGTCP2_ROOT "${source}" CACHE PATH "ngtcp2 source tree" FORCE)
    if(NOT EXISTS "${source}/lib/includes/ngtcp2/ngtcp2.h")
        message(FATAL_ERROR "Missing ngtcp2 source at ${source}. Extract the v${version} release or set QUIC_NGTCP2_ROOT.")
    endif()
endfunction()

function(voice_configure_wolfssl_component component_dir)
    if(NOT EXISTS "${WOLFSSL_ROOT}/wolfssl/ssl.h")
        message(FATAL_ERROR "Missing wolfSSL source at ${WOLFSSL_ROOT}; provide the pinned source tree or set WOLFSSL_ROOT")
    endif()
    set(template "${WOLFSSL_ROOT}/IDE/Espressif/ESP-IDF/examples/template/components/wolfssl")
    configure_file("${template}/CMakeLists.txt" "${component_dir}/CMakeLists.txt" COPYONLY)
    configure_file("${template}/Kconfig" "${component_dir}/Kconfig" COPYONLY)
    file(READ "${template}/include/user_settings.h" settings)
    string(REPLACE "\n#define NO_SESSION_CACHE\n" "\n" settings "${settings}")
    # The ngtcp2 backend uses AES-ECB and ChaCha20 for QUIC header protection.
    string(APPEND settings [[

#ifndef HAVE_AES_ECB
#define HAVE_AES_ECB
#endif
#ifndef HAVE_CHACHA
#define HAVE_CHACHA
#endif
#ifndef HAVE_POLY1305
#define HAVE_POLY1305
#endif
]])
    file(CONFIGURE OUTPUT "${component_dir}/include/user_settings.h" CONTENT "${settings}" @ONLY)
endfunction()
