# Builds the skeleton driver against an installed PAI:
#   cmake -S . -B build -DCMAKE_PREFIX_PATH=<pai prefix> && cmake --build build
# Without CMake: cc -std=c99 -shared -fPIC $(pkg-config --cflags pai-drv) skeleton.c -o libpai_drv_skeleton.so
cmake_minimum_required(VERSION 3.16)
project(pai_driver_skeleton LANGUAGES C)

find_package(pai 0.3 REQUIRED)

add_library(pai_drv_skeleton SHARED skeleton.c)
set_target_properties(pai_drv_skeleton PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
  C_VISIBILITY_PRESET hidden)
target_compile_options(pai_drv_skeleton PRIVATE -Wall -Wextra -Werror -pedantic)
target_link_libraries(pai_drv_skeleton PRIVATE pai::drv_abi)

install(TARGETS pai_drv_skeleton LIBRARY DESTINATION ${PAI_DRIVER_DIR})
