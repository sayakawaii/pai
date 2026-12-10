# Host path component (docs/adr/0005-host-path.md): C++20 over the C API, so
# that applications without C++26 modules (the OpenOLT agent) can use it.
add_library(pai_hostpath STATIC src/hostpath.cpp src/pon_backend.cpp)
add_library(pai::hostpath ALIAS pai_hostpath)
set_target_properties(pai_hostpath PROPERTIES EXPORT_NAME hostpath CXX_SCAN_FOR_MODULES OFF)
target_compile_features(pai_hostpath PUBLIC cxx_std_20)
target_compile_options(pai_hostpath PRIVATE -Wall -Wextra)
target_include_directories(pai_hostpath PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(pai_hostpath PUBLIC pai::c)

# Switch backend (pai/hostpath/sai.h): loads a SAI library at run time, so
# only the vendored headers are needed to build it.
if(PAI_HOSTPATH_SAI)
  target_sources(pai_hostpath PRIVATE src/sai_backend.cpp src/sai_multicast.cpp)
  target_include_directories(pai_hostpath PRIVATE
    ${PROJECT_SOURCE_DIR}/third_party/sai/inc ${PROJECT_SOURCE_DIR}/third_party/sai/experimental)
  target_link_libraries(pai_hostpath PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
  target_compile_definitions(pai_hostpath PUBLIC PAI_HOSTPATH_HAS_SAI=1)
endif()
