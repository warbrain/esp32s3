cmake_minimum_required(VERSION 3.24)
project(VoiceQuicProbe LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "This probe uses the Windows MsQuic and Schannel APIs")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/MsQuic.cmake")
voice_add_msquic()

add_executable(quic_voice_probe main.cpp certificate.cpp msquic_transport.cpp udp_proxy.cpp)
target_compile_features(quic_voice_probe PRIVATE cxx_std_20)
target_compile_definitions(quic_voice_probe PRIVATE QUIC_API_ENABLE_PREVIEW_FEATURES)
target_include_directories(quic_voice_probe PRIVATE "../../../firmware/tools/quic_probe/main")
target_link_libraries(quic_voice_probe PRIVATE voice_msquic_headers bcrypt crypt32 ncrypt ws2_32)
if(MSVC)
    target_compile_options(quic_voice_probe PRIVATE /W4 /permissive- /utf-8)
endif()
voice_stage_msquic(quic_voice_probe)

enable_testing()
add_test(NAME quic_voice_loopback COMMAND quic_voice_probe self-test)
set_tests_properties(quic_voice_loopback PROPERTIES TIMEOUT 30)
