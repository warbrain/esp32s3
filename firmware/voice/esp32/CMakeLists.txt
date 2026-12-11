# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

cmake_minimum_required(VERSION 3.16)

option(VOICE_DEVICE_TOOLS "Build USB screen mirroring into Voice" OFF)
option(VOICE_DEVICE_APPS "Build USB-loaded WebAssembly apps into Voice" OFF)
option(VOICE_WAKE_WORD "Build the optional offline wake-word model into Voice" OFF)
option(VOICE_BARGE_IN "Build acoustic interruption into the default Waveshare Voice profile" ON)
option(VOICE_LOCAL_OTA "Build manually confirmed local HTTPS firmware updates into Voice" OFF)
option(VOICE_QEMU "Build the Waveshare 1.75C QEMU profile" OFF)
option(VOICE_FRAME_PROFILE "Collect sampled local Voice uplink frame timings" OFF)
option(VOICE_AUDIO_SWITCH_PROFILE "Attribute diagnostic audio timings to task switches and ISR time" OFF)

# Optional machine-local trust settings; they never select or enable a transport.
# Reset old cache values so this file is the only source of device credentials.
set(VOICE_QUIC_HOST "")
set(VOICE_QUIC_SERVER_NAME "")
set(VOICE_QUIC_PORT "5443")
set(VOICE_QUIC_CA "")
set(VOICE_QUIC_NTP_HOST "pool.ntp.org")
set(VOICE_QUIC_DEVICE_KEY "")
set(VOICE_QUIC_LOCAL_CONFIG "${CMAKE_CURRENT_LIST_DIR}/voice_quic.local.cmake")
if(EXISTS "${VOICE_QUIC_LOCAL_CONFIG}")
    include("${VOICE_QUIC_LOCAL_CONFIG}")
endif()

# The Voice product builds the Waveshare 1.75C profile by default.
# SDKCONFIG_DEFAULTS selects a board profile for development.
if(NOT DEFINED SDKCONFIG_DEFAULTS AND "$ENV{SDKCONFIG_DEFAULTS}" STREQUAL "")
    set(SDKCONFIG_DEFAULTS
        sdkconfig.defaults
        devices/sdkconfig.voice
        devices/sdkconfig.voice-waveshare-s3-175c
        devices/sdkconfig.local-voice-175c)
    if(NOT DEFINED IDF_TARGET AND "$ENV{IDF_TARGET}" STREQUAL "")
        set(IDF_TARGET esp32s3)
    endif()
    if(VOICE_DEVICE_TOOLS)
        list(APPEND SDKCONFIG_DEFAULTS devices/sdkconfig.voice-mirror)
    endif()
    if(VOICE_DEVICE_APPS)
        list(APPEND SDKCONFIG_DEFAULTS devices/sdkconfig.voice-apps)
    endif()
    if(VOICE_WAKE_WORD)
        list(APPEND SDKCONFIG_DEFAULTS devices/sdkconfig.voice-wakeword)
    endif()
    if(VOICE_BARGE_IN)
        list(APPEND SDKCONFIG_DEFAULTS devices/sdkconfig.local-voice-barge-in)
    endif()
    if(VOICE_LOCAL_OTA)
        list(APPEND SDKCONFIG_DEFAULTS devices/sdkconfig.local-voice-ota)
    endif()
    if(VOICE_QEMU)
        list(APPEND SDKCONFIG_DEFAULTS devices/sdkconfig.local-voice-qemu)
    endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/voice_quic.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/project.cmake")
idf_build_set_property(VOICE_AUDIO_SWITCH_PROFILE "${VOICE_AUDIO_SWITCH_PROFILE}")
if(VOICE_DEVICE_TOOLS OR VOICE_DEVICE_APPS OR VOICE_WAKE_WORD OR VOICE_QEMU OR
   VOICE_FRAME_PROFILE OR VOICE_BUILD_LOCAL_LOCK OR
   IDF_TOOLCHAIN STREQUAL "clang" OR "$ENV{IDF_TOOLCHAIN}" STREQUAL "clang")
    idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
endif()
project(voice-watch)
if(VOICE_WAKE_WORD AND NOT CONFIG_VOICE_WAKEWORD_ENABLE)
    message(FATAL_ERROR "The requested wake-word build must enable CONFIG_VOICE_WAKEWORD_ENABLE")
endif()
if(VOICE_QEMU AND (NOT CONFIG_VOICE_BOARD_WAVESHARE_S3_175C
                  OR NOT CONFIG_ESPTOOLPY_FLASHSIZE_16MB OR NOT CONFIG_ESPTOOLPY_FLASHMODE_DIO
                  OR NOT CONFIG_SPIRAM_MODE_OCT OR CONFIG_SPIRAM_XIP_FROM_PSRAM
                  OR CONFIG_SPIRAM_FETCH_INSTRUCTIONS OR CONFIG_SPIRAM_RODATA))
    message(FATAL_ERROR "Use a separate QEMU build directory with the 1.75C QEMU sdkconfig")
endif()
if(VOICE_QEMU AND (NOT CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
                  OR NOT CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT
                  OR NOT CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES
                  OR CONFIG_VOICE_LOCAL_OTA_ENABLED))
    message(FATAL_ERROR "The 1.75C QEMU sdkconfig must retain image signing and rollback with the HTTPS updater disabled")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/cmake/esp_lvgl_adapter_fix.cmake")

if(VOICE_FRAME_PROFILE)
    if(NOT CONFIG_VOICE_LOCAL_VOICE)
        message(FATAL_ERROR "VOICE_FRAME_PROFILE requires local Voice")
    endif()
    idf_component_get_property(voice_library voice COMPONENT_LIB)
    target_compile_definitions(${voice_library} PRIVATE VOICE_VOICE_FRAME_PROFILE=1)
endif()

if(VOICE_AUDIO_SWITCH_PROFILE)
    if(NOT VOICE_FRAME_PROFILE OR NOT CONFIG_IDF_TARGET_ESP32S3 OR
       NOT CONFIG_ESP_TRACE_LIB_EXTERNAL OR NOT CONFIG_ESP_TRACE_TRANSPORT_NONE OR
       NOT CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS OR NOT CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER)
        message(FATAL_ERROR "VOICE_AUDIO_SWITCH_PROFILE requires the ESP32-S3 task-profile configuration")
    endif()
    idf_component_get_property(switch_profile_library voice_switch_profile COMPONENT_LIB)
    target_compile_definitions(${voice_library} PRIVATE VOICE_AUDIO_SWITCH_PROFILE=1)
    target_link_libraries(${voice_library} PRIVATE ${switch_profile_library})
endif()

if(CONFIG_IDF_TOOLCHAIN_CLANG AND CONFIG_IDF_TARGET_ESP32S3)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/clang_compat.cmake")
endif()

foreach(component wolfssl ngtcp2)
    idf_component_get_property(component_library ${component} COMPONENT_LIB)
    target_compile_definitions(${component_library} PRIVATE
        WOLFSSL_USER_SETTINGS WOLFSSL_QUIC MICRO_SESSION_CACHE OPENSSL_ALL WOLFSSL_SNI HAVE_ALPN
        NO_ESP32_CRYPT NO_WOLFSSL_ESP32_CRYPT_HASH NO_WOLFSSL_ESP32_CRYPT_AES NO_WOLFSSL_ESP32_CRYPT_RSA_PRI)
    if(component STREQUAL "wolfssl")
        target_compile_options(${component_library} PRIVATE -Wno-error=cpp)
    endif()
endforeach()

# The application target collects every component's include paths. Set this
# after ESP-IDF creates its component directories so their rules stay unchanged.
if(CMAKE_HOST_WIN32 AND CMAKE_GENERATOR MATCHES "^Ninja")
    set(CMAKE_NINJA_FORCE_RESPONSE_FILE ON)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/validate_config.cmake")

if(CONFIG_VOICE_LOCAL_VOICE AND CONFIG_BT_NIMBLE_MAX_BONDS EQUAL 1
   AND IDF_VERSION_MAJOR EQUAL 6 AND IDF_VERSION_MINOR EQUAL 1)
    # GCC 15 diagnoses NimBLE's NVS bond-order check even though the
    # single-bond store cannot enter its sorting loop.
    idf_component_get_property(bt_target bt COMPONENT_LIB)
    set_source_files_properties(
        "${IDF_PATH}/components/bt/host/nimble/nimble/nimble/host/store/config/src/ble_store_nvs.c"
        TARGET_DIRECTORY ${bt_target} PROPERTIES COMPILE_OPTIONS "-Wno-error=array-bounds")
endif()
