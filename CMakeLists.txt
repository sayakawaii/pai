cmake_minimum_required(VERSION 3.30)

project(pai
  VERSION 0.6.0
  DESCRIPTION "PAI - PON Abstraction Interface"
  LANGUAGES C CXX)

option(PAI_BUILD_VPAI "Build the vpai virtual chip driver" ON)
option(PAI_BUILD_TOOLS "Build paictl" ON)
option(PAI_BUILD_TESTS "Build unit and conformance tests" ON)
option(PAI_BUILD_OPENOLT "Build the OpenOLT gRPC agent when gRPC C++ is available" ON)
option(PAI_BUILD_HOSTPATH "Build the host path component (traps and packet I/O)" ON)
option(PAI_BUILD_SAI_PON "Build the SAI experimental PON API library on PAI (prototype)" ON)
include(CMakeDependentOption)
cmake_dependent_option(PAI_HOSTPATH_SAI "Build the host path's SAI switch backend" ON
  "PAI_BUILD_HOSTPATH;CMAKE_SYSTEM_NAME STREQUAL Linux" OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(GNUInstallDirs)
find_package(Threads REQUIRED)

# Southbound C ABI: header only, consumable from C99 and any C++ standard.
add_library(pai_drv_abi INTERFACE)
add_library(pai::drv_abi ALIAS pai_drv_abi)
set_target_properties(pai_drv_abi PROPERTIES EXPORT_NAME drv_abi)
target_include_directories(pai_drv_abi INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

# Northbound C++26 module `pai` plus the core runtime.
add_library(pai_core)
add_library(pai::core ALIAS pai_core)
set_target_properties(pai_core PROPERTIES EXPORT_NAME core)
target_compile_features(pai_core PUBLIC cxx_std_26)
target_sources(pai_core
  PUBLIC
    FILE_SET CXX_MODULES FILES
      modules/pai/pai.cppm
      modules/pai/base.cppm
      modules/pai/async.cppm
      modules/pai/metadata.cppm
      modules/pai/api.cppm
  PRIVATE
    src/core/metadata.cpp
    src/core/context.cpp
    src/core/objects.cpp)
target_link_libraries(pai_core PUBLIC pai::drv_abi Threads::Threads PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(pai_core PRIVATE -Wall -Wextra)
target_compile_definitions(pai_core PRIVATE
  PAI_DEFAULT_DRIVER_DIR="${CMAKE_INSTALL_FULL_LIBDIR}/pai")

# Northbound C API (include/pai/pai.h) for applications in other languages.
add_library(pai_c SHARED src/capi/pai_c.cpp)
add_library(pai::c ALIAS pai_c)
set_target_properties(pai_c PROPERTIES
  EXPORT_NAME c
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR})
target_compile_features(pai_c PRIVATE cxx_std_26)
target_compile_options(pai_c PRIVATE -Wall -Wextra)
target_link_libraries(pai_c PUBLIC pai::drv_abi PRIVATE pai::core)
# pai_core is linked in whole; only the C entry points leave the library.
target_link_options(pai_c PRIVATE "-Wl,--version-script=${PROJECT_SOURCE_DIR}/cmake/pai_c.map")
set_property(TARGET pai_c APPEND PROPERTY LINK_DEPENDS ${PROJECT_SOURCE_DIR}/cmake/pai_c.map)

if(PAI_BUILD_VPAI)
  add_subdirectory(drivers/vpai)
endif()

if(PAI_BUILD_HOSTPATH)
  add_subdirectory(hostpath)
endif()

if(PAI_BUILD_TOOLS)
  add_subdirectory(tools/paictl)
  if(PAI_BUILD_VPAI)
    add_subdirectory(tools/onusim)
  endif()
  add_subdirectory(fixtures/command)
endif()

set(PAI_HAVE_OPENOLT OFF)
if(PAI_BUILD_OPENOLT)
  find_package(PkgConfig)
  if(PkgConfig_FOUND)
    pkg_check_modules(PAI_GRPC QUIET grpc++ protobuf)
  endif()
  if(PAI_GRPC_FOUND AND TARGET pai_hostpath)
    add_subdirectory(adapters/openolt)
    add_subdirectory(drivers/openolt)
    set(PAI_HAVE_OPENOLT ON)
  else()
    message(STATUS "gRPC C++ or the host path component not found: not building the OpenOLT agent")
  endif()
endif()

set(PAI_HAVE_SAI_PON OFF)
if(PAI_BUILD_SAI_PON)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_subdirectory(adapters/sai_pon)
    set(PAI_HAVE_SAI_PON ON)
  else()
    message(STATUS "Python 3 not found: not building the SAI PON API library")
  endif()
endif()

if(PAI_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

install(TARGETS pai_core pai_drv_abi pai_c
  EXPORT pai-targets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  FILE_SET CXX_MODULES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pai/modules)
install(DIRECTORY include/pai DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
if(PAI_BUILD_HOSTPATH)
  install(TARGETS pai_hostpath EXPORT pai-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
  install(DIRECTORY hostpath/include/pai DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()

# Package for consumers: find_package(pai) gives pai::drv_abi (C header only,
# for driver vendors) and pai::core (C++26 module, for applications).
include(CMakePackageConfigHelpers)
set(PAI_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/pai)
install(EXPORT pai-targets
  NAMESPACE pai::
  FILE paiTargets.cmake
  DESTINATION ${PAI_CMAKE_DIR}
  CXX_MODULES_DIRECTORY modules)
configure_package_config_file(cmake/paiConfig.cmake.in ${PROJECT_BINARY_DIR}/paiConfig.cmake
  INSTALL_DESTINATION ${PAI_CMAKE_DIR})
# Until 1.0 every minor may change the ABI, so only the same minor is compatible.
write_basic_package_version_file(${PROJECT_BINARY_DIR}/paiConfigVersion.cmake
  COMPATIBILITY SameMinorVersion)
install(FILES ${PROJECT_BINARY_DIR}/paiConfig.cmake ${PROJECT_BINARY_DIR}/paiConfigVersion.cmake
  DESTINATION ${PAI_CMAKE_DIR})

# pkg-config for driver vendors outside CMake: the ABI is a single C header.
file(RELATIVE_PATH PAI_PC_TO_PREFIX ${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig ${CMAKE_INSTALL_PREFIX})
configure_file(cmake/pai-drv.pc.in ${PROJECT_BINARY_DIR}/pai-drv.pc @ONLY)
configure_file(cmake/pai.pc.in ${PROJECT_BINARY_DIR}/pai.pc @ONLY)
install(FILES ${PROJECT_BINARY_DIR}/pai-drv.pc ${PROJECT_BINARY_DIR}/pai.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
