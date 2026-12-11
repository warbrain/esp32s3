if(CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_register(REQUIRES wolfssl lwip)
    return()
endif()

file(GLOB sources "${QUIC_NGTCP2_ROOT}/lib/*.c")
file(STRINGS "${QUIC_NGTCP2_ROOT}/CMakeLists.txt" project_line REGEX "^project\\(ngtcp2 VERSION " LIMIT_COUNT 1)
if(NOT project_line MATCHES "^project\\(ngtcp2 VERSION ([0-9]+)\\.([0-9]+)\\.([0-9]+)[ )]")
    message(FATAL_ERROR "Unable to read the version of ngtcp2 at ${QUIC_NGTCP2_ROOT}")
endif()
set(PACKAGE_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
math(EXPR PACKAGE_VERSION_NUM "(${CMAKE_MATCH_1} << 16) | (${CMAKE_MATCH_2} << 8) | ${CMAKE_MATCH_3}"
    OUTPUT_FORMAT HEXADECIMAL)
configure_file("${QUIC_NGTCP2_ROOT}/lib/includes/ngtcp2/version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/include/ngtcp2/version.h" @ONLY)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/include/wolfssl/options.h"
    "/* wolfSSL uses the ESP-IDF user_settings.h. */\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/config.h" [=[
#define HAVE_ARPA_INET_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_UNISTD_H 1
#define HAVE_ENDIAN_H 1
#define HAVE_DECL_BE64TOH 1
#define HAVE_WOLFSSL 1
]=])
idf_component_register(SRCS ${sources} "${QUIC_NGTCP2_ROOT}/crypto/shared.c"
        "${QUIC_NGTCP2_ROOT}/crypto/wolfssl/wolfssl.c"
    INCLUDE_DIRS "${QUIC_NGTCP2_ROOT}/lib/includes" "${QUIC_NGTCP2_ROOT}/crypto/includes"
        "${CMAKE_CURRENT_BINARY_DIR}/include"
    PRIV_INCLUDE_DIRS "${QUIC_NGTCP2_ROOT}/lib" "${QUIC_NGTCP2_ROOT}/crypto" "${CMAKE_CURRENT_BINARY_DIR}"
    REQUIRES wolfssl lwip)
set_source_files_properties("${QUIC_NGTCP2_ROOT}/crypto/wolfssl/wolfssl.c"
    PROPERTIES COMPILE_OPTIONS "-Wno-error=cpp")
target_compile_definitions(${COMPONENT_LIB} PRIVATE HAVE_CONFIG_H NGTCP2_STATICLIB)
# Keep the transport library within the 1.75C signed OTA image budget.
if(CONFIG_COMPILER_OPTIMIZATION_PERF)
    target_compile_options(${COMPONENT_LIB} PRIVATE -Os)
endif()
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=format
    "$<$<C_COMPILER_ID:GNU>:-Wno-error=maybe-uninitialized>")
