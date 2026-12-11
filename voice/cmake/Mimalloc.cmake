include_guard(GLOBAL)

option(HMI_AUDIOCPP_SDK_MIMALLOC "Use the bundled mimalloc for Windows GGML host-buffer allocations" ${WIN32})

function(hmi_enable_ggml_mimalloc)
  set(HMI_AUDIOCPP_MIMALLOC_VERSION "" PARENT_SCOPE)
  set(HMI_AUDIOCPP_MIMALLOC_LICENSE "" PARENT_SCOPE)
  if(NOT HMI_AUDIOCPP_SDK_MIMALLOC)
    return()
  endif()

  if(NOT WIN32)
    message(FATAL_ERROR "HMI_AUDIOCPP_SDK_MIMALLOC is available for the Windows SDK")
  endif()
  if(NOT TARGET ggml-base)
    message(FATAL_ERROR "Enable mimalloc after defining the GGML SDK targets")
  endif()

  get_target_property(_ggml_dir ggml-base SOURCE_DIR)
  set(_ggml_core "${_ggml_dir}/ggml.c")
  if(EXISTS "${_ggml_core}")
    file(STRINGS "${_ggml_core}" _allocator_hooks
      REGEX "^[ \t]*(return[ \t]+mi_malloc_aligned|mi_free)[ \t]*\\(")
  endif()
  if(NOT _allocator_hooks MATCHES "mi_malloc_aligned" OR NOT _allocator_hooks MATCHES "mi_free")
    message(FATAL_ERROR "The selected GGML source lacks the mimalloc allocation hooks: ${_ggml_core}. Disable HMI_AUDIOCPP_SDK_MIMALLOC or use the bundled GGML source.")
  endif()

  set(_version "3.7.2")
  get_filename_component(_source "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../3rd_party/mimalloc" ABSOLUTE)
  if(NOT EXISTS "${_source}/include/mimalloc.h" OR NOT EXISTS "${_source}/LICENSE")
    message(FATAL_ERROR "The vendored mimalloc sources are incomplete: ${_source}")
  endif()
  file(STRINGS "${_source}/include/mimalloc.h" _version_line
    REGEX "^#define[ \t]+MI_MALLOC_VERSION[ \t]+30702([ \t]|$)")
  if(NOT _version_line)
    message(FATAL_ERROR "The Windows SDK requires the vendored mimalloc ${_version} source")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_ggml_core}" "${_source}/include/mimalloc.h")

  # Only GGML's explicit mi_* calls use this library. Leave the process CRT and
  # allocations made by other SDK components alone.
  set(MI_OVERRIDE OFF)
  set(MI_WIN_REDIRECT OFF)
  set(MI_BUILD_SHARED OFF)
  set(MI_BUILD_STATIC ON)
  set(MI_BUILD_OBJECT OFF)
  set(MI_BUILD_TESTS OFF)
  add_subdirectory("${_source}" "${CMAKE_CURRENT_BINARY_DIR}/mimalloc" EXCLUDE_FROM_ALL)
  target_compile_definitions(ggml-base PRIVATE HMI_GGML_MIMALLOC=1)
  target_link_libraries(ggml-base PRIVATE mimalloc-static)

  set(HMI_AUDIOCPP_MIMALLOC_VERSION "${_version}" PARENT_SCOPE)
  set(HMI_AUDIOCPP_MIMALLOC_LICENSE "${_source}/LICENSE" PARENT_SCOPE)
endfunction()
