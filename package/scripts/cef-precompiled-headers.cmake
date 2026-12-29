# CMake reads this after CEF's own `project()`. Every file of the wrapper includes the same large headers, so it compiles
# them once. The machine code stays the same. A unity build would be faster still, but it also links CEF's loader of a
# separate library (`libcef_dll_dylib.cc`), whose functions crash until `cef_load_library` is called.
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL target_precompile_headers libcef_dll_wrapper PRIVATE
  "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/include/cef_app.h>"
  "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/include/cef_client.h>"
  "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/libcef_dll/cpptoc/cpptoc_ref_counted.h>"
  "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/libcef_dll/ctocpp/ctocpp_ref_counted.h>"
  "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/libcef_dll/shutdown_checker.h>")
# The two Objective-C++ files cannot use headers compiled as C++.
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL set_source_files_properties
  "${CMAKE_SOURCE_DIR}/libcef_dll/wrapper/cef_scoped_library_loader_mac.mm"
  "${CMAKE_SOURCE_DIR}/libcef_dll/wrapper/cef_scoped_sandbox_context_mac.mm"
  TARGET_DIRECTORY libcef_dll_wrapper PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
