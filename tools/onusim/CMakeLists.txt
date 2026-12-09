# Like vpai, C++17: it is the ONU side of vpai's wire protocol.
add_executable(pai_onusim main.cpp)
set_target_properties(pai_onusim PROPERTIES
  OUTPUT_NAME pai-onusim
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(pai_onusim PRIVATE vpai_sim Threads::Threads)
target_compile_options(pai_onusim PRIVATE -Wall -Wextra)

install(TARGETS pai_onusim RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
