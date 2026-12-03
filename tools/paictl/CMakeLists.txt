find_package(nlohmann_json 3.10 REQUIRED)

add_executable(paictl main.cpp)
target_compile_features(paictl PRIVATE cxx_std_26)
target_include_directories(paictl PRIVATE ${PROJECT_SOURCE_DIR}/drivers/vpai ${PROJECT_SOURCE_DIR}/tools/common)
target_link_libraries(paictl PRIVATE pai::core nlohmann_json::nlohmann_json)
# Find libpai_drv_<name>.so next to the binary's build tree and install tree.
set_target_properties(paictl PROPERTIES
  BUILD_RPATH "${PROJECT_BINARY_DIR}/drivers/vpai"
  INSTALL_RPATH "${CMAKE_INSTALL_FULL_LIBDIR}/pai")

install(TARGETS paictl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
