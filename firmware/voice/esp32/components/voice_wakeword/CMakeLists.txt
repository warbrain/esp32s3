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

# Offline wake word session, feature extraction and Hey Jarvis inference.
# A build with wake word disabled does not link the model or its dependencies.
set(srcs)
set(includes)
if(CONFIG_VOICE_WAKEWORD_ENABLE)
    list(APPEND srcs "voice_wakeword_core.c" "ww_detector.c" "ww_frontend.c" "ww_runner_tflm.cpp")
    set(HEY_JARVIS_TFLITE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/models/hey_jarvis.tflite")
    configure_file(hey_jarvis_tflite.S.in "${CMAKE_CURRENT_BINARY_DIR}/hey_jarvis_tflite.S" @ONLY)
    set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/hey_jarvis_tflite.S"
                                PROPERTIES OBJECT_DEPENDS "${HEY_JARVIS_TFLITE_PATH}")
    list(APPEND srcs "${CMAKE_CURRENT_BINARY_DIR}/hey_jarvis_tflite.S")
    list(APPEND includes "include")
endif()

# Requirements are collected in an early pass before Kconfig values exist,
# so they are unconditional.
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS ${includes}
    PRIV_REQUIRES esp_timer
)
