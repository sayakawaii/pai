# SAI's experimental PON API on the northbound C API: a SAI library
# (sai_api_initialize, sai_api_query, ...) for SAI_API_PON and SAI_API_SWITCH.
set(SAI_PON_HEADER ${PROJECT_SOURCE_DIR}/third_party/sai/experimental/saiexperimentalpon.h)
set(SAI_PON_GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)
add_custom_command(
  OUTPUT ${SAI_PON_GEN}/pon_api_members.inc
  COMMAND ${CMAKE_COMMAND} -E make_directory ${SAI_PON_GEN}
  COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gen_api_table.py ${SAI_PON_HEADER}
          ${SAI_PON_GEN}/pon_api_members.inc
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/gen_api_table.py ${SAI_PON_HEADER}
  COMMENT "sai_pon_api_t members"
  VERBATIM)

add_library(pai_sai_pon SHARED sai_pon.cpp ${SAI_PON_GEN}/pon_api_members.inc)
set_target_properties(pai_sai_pon PROPERTIES CXX_SCAN_FOR_MODULES OFF OUTPUT_NAME pai-sai-pon)
target_compile_features(pai_sai_pon PRIVATE cxx_std_20)
target_compile_options(pai_sai_pon PRIVATE -Wall -Wextra)
target_include_directories(pai_sai_pon PRIVATE ${SAI_PON_GEN}
  ${PROJECT_SOURCE_DIR}/third_party/sai/inc ${PROJECT_SOURCE_DIR}/third_party/sai/experimental)
target_link_libraries(pai_sai_pon PRIVATE pai::c Threads::Threads)
target_link_options(pai_sai_pon PRIVATE "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/sai_pon.map")
set_property(TARGET pai_sai_pon APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/sai_pon.map)
