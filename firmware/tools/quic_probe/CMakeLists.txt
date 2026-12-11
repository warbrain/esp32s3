cmake_minimum_required(VERSION 3.22)

set(probe_deps "${CMAKE_CURRENT_LIST_DIR}/../../build/quic-probe")
set(WOLFSSL_ROOT "${probe_deps}/wolfssl-5.9.4-stable" CACHE PATH "wolfSSL 5.9.4 source tree")
include("${CMAKE_CURRENT_LIST_DIR}/quic_dependencies.cmake")
voice_select_ngtcp2_source("${probe_deps}")
set(QUIC_PROBE_CA "" CACHE FILEPATH "PEM certificate trusted by the test client")

set(wolf_component "${CMAKE_BINARY_DIR}/probe_components/wolfssl")
voice_configure_wolfssl_component("${wolf_component}")
set(EXTRA_COMPONENT_DIRS "${wolf_component}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
# This wolfSSL release still references the pre-IDF-6 hardware crypto APIs.
add_compile_definitions(WOLFSSL_USER_SETTINGS WOLFSSL_QUIC MICRO_SESSION_CACHE OPENSSL_ALL WOLFSSL_SNI
    NO_ESP32_CRYPT NO_WOLFSSL_ESP32_CRYPT_HASH NO_WOLFSSL_ESP32_CRYPT_AES NO_WOLFSSL_ESP32_CRYPT_RSA_PRI)
project(quic_voice_probe)

foreach(component wolfssl ngtcp2 main)
    idf_component_get_property(component_library ${component} COMPONENT_LIB)
    target_compile_definitions(${component_library} PRIVATE HAVE_ALPN)
    target_compile_options(${component_library} PRIVATE -Wno-error=cpp)
endforeach()
