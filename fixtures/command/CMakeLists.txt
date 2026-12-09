# Conformance fixture that runs a lab script for every stimulus.
add_library(pai_fixture_command SHARED command_fixture.cpp)
set_target_properties(pai_fixture_command PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_SCAN_FOR_MODULES OFF
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
target_link_libraries(pai_fixture_command PRIVATE pai::drv_abi)
target_compile_options(pai_fixture_command PRIVATE -Wall -Wextra)

install(TARGETS pai_fixture_command LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/pai)
install(FILES lab-script.example DESTINATION ${CMAKE_INSTALL_DATADIR}/pai/fixtures)
