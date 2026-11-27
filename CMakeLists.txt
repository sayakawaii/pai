cmake_minimum_required(VERSION 3.30)

project(pai
  VERSION 0.1.0
  DESCRIPTION "PAI - PON Abstraction Interface"
  LANGUAGES C CXX)

option(PAI_BUILD_VPAI "Build the vpai virtual chip driver" ON)
option(PAI_BUILD_TOOLS "Build paictl" ON)
option(PAI_BUILD_TESTS "Build unit and conformance tests" ON)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(GNUInstallDirs)
find_package(Threads REQUIRED)

# Southbound C ABI: header only, consumable from C99 and any C++ standard.
add_library(pai_drv_abi INTERFACE)
add_library(pai::drv_abi ALIAS pai_drv_abi)
target_include_directories(pai_drv_abi INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

# Northbound C++26 module `pai` plus the core runtime.
add_library(pai_core)
add_library(pai::core ALIAS pai_core)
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

if(PAI_BUILD_VPAI)
  add_subdirectory(drivers/vpai)
endif()

if(PAI_BUILD_TOOLS)
  add_subdirectory(tools/paictl)
endif()

if(PAI_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

install(TARGETS pai_core pai_drv_abi
  EXPORT pai-targets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  FILE_SET CXX_MODULES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pai/modules)
install(DIRECTORY include/pai DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
