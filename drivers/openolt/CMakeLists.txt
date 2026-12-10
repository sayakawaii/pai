# PAI driver for an OLT running an OpenOLT agent (gRPC client of openolt.proto).
add_library(pai_drv_openolt SHARED driver.cpp)
set_target_properties(pai_drv_openolt PROPERTIES
  CXX_SCAN_FOR_MODULES OFF
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
target_compile_features(pai_drv_openolt PRIVATE cxx_std_20)
target_compile_options(pai_drv_openolt PRIVATE -Wall -Wextra)
target_compile_definitions(pai_drv_openolt PRIVATE PAI_PROJECT_VERSION="${PROJECT_VERSION}")
target_link_libraries(pai_drv_openolt PRIVATE pai::drv_abi pai_openolt_proto Threads::Threads)
# Only pai_drv_get_api leaves the library, not the generated protobuf code.
target_link_options(pai_drv_openolt PRIVATE "-Wl,--exclude-libs,ALL")
install(TARGETS pai_drv_openolt LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/pai)
