# CMake reads this after CEF's own `project()`. The wrapper is 215 small files that all include the same large headers, so
# most of them are compiled in groups of 16, and the headers only once.
include("${CMAKE_CURRENT_LIST_DIR}/cef-precompiled-headers.cmake")
function(join_wrapper_sources)
  # These helpers stay separate, because the linker takes only those that are used. One of them needs another library.
  file(GLOB helpers "${CMAKE_SOURCE_DIR}/libcef_dll/wrapper/*.cc")
  set_source_files_properties(${helpers} TARGET_DIRECTORY libcef_dll_wrapper PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
  set_target_properties(libcef_dll_wrapper PROPERTIES UNITY_BUILD ON UNITY_BUILD_BATCH_SIZE 16)
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL join_wrapper_sources)
