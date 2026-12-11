# QUIC is always compiled for the local Voice firmware. Machine-specific trust
# material is optional for a setup using the Bluetooth transport.
set(voice_quic_deps "${CMAKE_CURRENT_LIST_DIR}/../build/quic-deps")
set(WOLFSSL_ROOT "${voice_quic_deps}/wolfssl-5.9.4-stable" CACHE PATH "wolfSSL source tree")
include("${CMAKE_CURRENT_LIST_DIR}/../../../tools/quic_probe/quic_dependencies.cmake")
voice_select_ngtcp2_source("${voice_quic_deps}")

if(NOT DEFINED VOICE_QUIC_HOST)
    set(VOICE_QUIC_HOST "")
endif()
if(NOT DEFINED VOICE_QUIC_SERVER_NAME)
    set(VOICE_QUIC_SERVER_NAME "")
endif()
if(NOT DEFINED VOICE_QUIC_PORT)
    set(VOICE_QUIC_PORT "5443")
endif()
if(NOT DEFINED VOICE_QUIC_CA)
    set(VOICE_QUIC_CA "")
endif()
if(NOT DEFINED VOICE_QUIC_NTP_HOST)
    set(VOICE_QUIC_NTP_HOST "pool.ntp.org")
endif()
if(NOT DEFINED VOICE_QUIC_DEVICE_KEY OR VOICE_QUIC_DEVICE_KEY STREQUAL "")
    set(VOICE_QUIC_DEVICE_KEY "$ENV{VOICE_QUIC_DEVICE_KEY}")
endif()

set(voice_quic_configured 0)
set(voice_quic_has_settings FALSE)
foreach(setting VOICE_QUIC_HOST VOICE_QUIC_SERVER_NAME VOICE_QUIC_CA VOICE_QUIC_DEVICE_KEY)
    if(NOT "${${setting}}" STREQUAL "")
        set(voice_quic_has_settings TRUE)
    endif()
endforeach()

if(voice_quic_has_settings)
    string(LENGTH "${VOICE_QUIC_DEVICE_KEY}" voice_quic_key_size)
    if((NOT VOICE_QUIC_HOST MATCHES "^[0-9]+[.][0-9]+[.][0-9]+[.][0-9]+$" AND
        NOT VOICE_QUIC_HOST MATCHES "^[A-Za-z0-9][A-Za-z0-9.-]*$") OR
       NOT VOICE_QUIC_SERVER_NAME MATCHES "^[-.A-Za-z0-9]+$" OR
       NOT VOICE_QUIC_NTP_HOST MATCHES "^[-.A-Za-z0-9]+$" OR
       NOT VOICE_QUIC_PORT MATCHES "^[0-9]+$" OR VOICE_QUIC_PORT LESS 1 OR VOICE_QUIC_PORT GREATER 65535 OR
       NOT EXISTS "${VOICE_QUIC_CA}" OR
       NOT voice_quic_key_size EQUAL 64 OR NOT VOICE_QUIC_DEVICE_KEY MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR "QUIC local settings are incomplete or invalid; set a host name or IPv4 address, server name, port, CA PEM and a 64-character lowercase device key")
    endif()
    set(voice_quic_configured 1)
else()
    set(VOICE_QUIC_HOST "127.0.0.1")
    set(VOICE_QUIC_SERVER_NAME "127.0.0.1")
    string(REPEAT "0" 64 VOICE_QUIC_DEVICE_KEY)
endif()

set(voice_quic_dir "${CMAKE_BINARY_DIR}/voice_quic")
set(wolf_component "${voice_quic_dir}/components/wolfssl")
voice_configure_wolfssl_component("${wolf_component}")

if(voice_quic_configured)
    configure_file("${VOICE_QUIC_CA}" "${voice_quic_dir}/voice_quic_ca.pem" COPYONLY)
else()
    file(WRITE "${voice_quic_dir}/voice_quic_ca.pem" "QUIC trust settings are not configured.\n")
endif()
file(CONFIGURE OUTPUT "${voice_quic_dir}/voice_quic_config.h" CONTENT [[
#pragma once
#define VOICE_QUIC_CONFIGURED @voice_quic_configured@
#define VOICE_QUIC_HOST "@VOICE_QUIC_HOST@"
#define VOICE_QUIC_SERVER_NAME "@VOICE_QUIC_SERVER_NAME@"
#define VOICE_QUIC_PORT @VOICE_QUIC_PORT@
#define VOICE_QUIC_DEVICE_KEY "@VOICE_QUIC_DEVICE_KEY@"
#define VOICE_QUIC_NTP_HOST "@VOICE_QUIC_NTP_HOST@"
]] @ONLY)
list(APPEND EXTRA_COMPONENT_DIRS "${wolf_component}"
    "${CMAKE_CURRENT_LIST_DIR}/../../../tools/quic_probe/components/ngtcp2")
