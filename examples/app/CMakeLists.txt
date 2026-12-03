# Builds an application against an installed PAI (C++26 modules, GCC 15+):
#   cmake -G Ninja -S . -B build -DCMAKE_PREFIX_PATH=<pai prefix> && cmake --build build
cmake_minimum_required(VERSION 3.30)
project(pai_example_app LANGUAGES CXX)

find_package(pai 0.3 REQUIRED)

add_executable(pai-example-app main.cpp)
target_compile_features(pai-example-app PRIVATE cxx_std_26)
# The installed module interfaces are compiled as strict C++26; the importer must match.
set_target_properties(pai-example-app PROPERTIES CXX_SCAN_FOR_MODULES ON CXX_EXTENSIONS OFF)
target_link_libraries(pai-example-app PRIVATE pai::core)
