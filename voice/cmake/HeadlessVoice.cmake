# Use the native SDK directly for the shared headless ASR/TTS endpoints.
set(_voice_native "${PROJECT_SOURCE_DIR}/3rd_party/native/source")
hmi_require_third_party_path("${_voice_native}" "Native inference dependency")
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(AUDIOCPP_BUILD_C_API ON)
set(AUDIOCPP_DEPLOYMENT_BUILD ON)
set(AUDIOCPP_MODEL_SET custom CACHE STRING "Voice headless model set" FORCE)
set(AUDIOCPP_MODELS "qwen3_asr;qwen3_tts;voxcpm2" CACHE STRING "Voice headless model set" FORCE)
set(AUDIOCPP_BUILD_NATIVE_MODEL_MANAGER OFF)
option(ENGINE_ENABLE_NATIVE_CPU "Build ggml CPU kernels for the build host's ISA" OFF)
set(_voice_openmp_default ON)
if(APPLE)
  set(_voice_openmp_default OFF)
endif()
option(HMI_ENABLE_OPENMP "Enable OpenMP in the native SDK" ${_voice_openmp_default})
set(ENGINE_ENABLE_OPENMP ${HMI_ENABLE_OPENMP})
add_subdirectory("${_voice_native}" "${CMAKE_CURRENT_BINARY_DIR}/native-sdk" EXCLUDE_FROM_ALL)

find_package(Threads REQUIRED)
add_executable(voice
  src/main_headless.cpp
  src/server/inference_session_native.cpp
  src/server/inference_http.cpp
  src/util/json_reader.cpp
  src/util/json_writer.cpp)
target_include_directories(voice PRIVATE "${PROJECT_SOURCE_DIR}/src" "${_voice_native}/include")
target_include_directories(voice SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/3rd_party/httplib")
target_link_libraries(voice PRIVATE audiocpp Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
  target_compile_options(voice PRIVATE -Wall -Wextra -Wpedantic)
endif()
set_target_properties(voice PROPERTIES BUILD_RPATH_USE_ORIGIN ON)

include(CTest)
if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(headless_inference_queue_test tests/inference_queue_tests.cpp)
  target_include_directories(headless_inference_queue_test PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(headless_inference_queue_test PRIVATE Threads::Threads)
  add_test(NAME headless_inference_queue COMMAND headless_inference_queue_test)
  set_tests_properties(headless_inference_queue PROPERTIES TIMEOUT 20)
  add_test(NAME headless_voice_help COMMAND voice --help)
  add_test(NAME headless_voice_rejects_invalid_port COMMAND voice --port 0)
  set_tests_properties(headless_voice_rejects_invalid_port PROPERTIES WILL_FAIL TRUE)
  add_test(NAME headless_http_smoke
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/headless_http_smoke.py" $<TARGET_FILE:voice>)
  add_test(NAME headless_native_export_surface
    COMMAND "${Python3_EXECUTABLE}" "${_voice_native}/tests/capi/export_surface.py"
      --build-dir "${CMAKE_BINARY_DIR}" --header "${_voice_native}/include/audiocpp.h" --require-tool)
endif()
