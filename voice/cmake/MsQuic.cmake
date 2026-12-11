include_guard(GLOBAL)

function(voice_add_msquic)
  get_filename_component(source_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../3rd_party/msquic" ABSOLUTE)
  set(build_dir "${CMAKE_CURRENT_BINARY_DIR}/msquic")

  # The Windows user-mode build uses Schannel and the bundled XDP headers.
  set(QUIC_TLS_LIB "schannel" CACHE STRING "TLS provider for bundled MsQuic" FORCE)
  set(QUIC_OUTPUT_DIR "${build_dir}/bin/$<CONFIG>" CACHE STRING "Bundled MsQuic output directory" FORCE)
  set(QUIC_BUILD_SHARED ON)
  set(QUIC_BUILD_TOOLS OFF)
  set(QUIC_BUILD_TEST OFF)
  set(QUIC_BUILD_PERF OFF)
  # The sources come from a pinned snapshot within the Voice repository.
  set(QUIC_SOURCE_LINK OFF)
  set(QUIC_EMBED_GIT_HASH OFF)
  add_subdirectory("${source_dir}" "${build_dir}" EXCLUDE_FROM_ALL)

  if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    # MSVC's analyzer rejects a masked two-bit value against the QUIC varint range.
    set_property(SOURCE "${source_dir}/src/core/crypto_tls.c" TARGET_DIRECTORY core
      APPEND PROPERTY COMPILE_OPTIONS /wd28020)
  endif()

  add_library(voice_msquic_headers INTERFACE)
  target_include_directories(voice_msquic_headers SYSTEM INTERFACE "${source_dir}/src/inc")
endfunction()

function(voice_stage_msquic executable)
  # MsQuic is loaded at runtime. Refresh it even when the executable does not relink.
  add_custom_target(${executable}_msquic_runtime
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${executable}>"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:msquic>"
      "$<TARGET_FILE_DIR:${executable}>/msquic.dll"
    DEPENDS msquic
    VERBATIM)
  add_dependencies(${executable} ${executable}_msquic_runtime)
endfunction()
