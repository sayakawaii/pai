# vpai is built as C++17 on purpose: a vendor driver only needs pai_drv.h.
find_package(PkgConfig REQUIRED)
pkg_check_modules(RDKAFKA REQUIRED IMPORTED_TARGET rdkafka++)
find_package(nlohmann_json 3.10 REQUIRED)

# Wire codec, Kafka transport and simulated ONUs, shared by the driver and
# pai-onusim.
add_library(vpai_sim STATIC
  codec.cpp
  kafka_transport.cpp
  omci_codec.cpp
  omci_me.cpp
  onu_fleet.cpp)
set_target_properties(vpai_sim PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(vpai_sim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(vpai_sim PUBLIC PkgConfig::RDKAFKA nlohmann_json::nlohmann_json)
target_compile_options(vpai_sim PRIVATE -Wall -Wextra)

add_library(pai_drv_vpai SHARED
  driver.cpp
  entry.cpp
  loopback.cpp
  phy.cpp
  flow.cpp
  hostpath.cpp
  protection.cpp
  switchport.cpp
  twdm.cpp
  warm.cpp)
set_target_properties(pai_drv_vpai PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(pai_drv_vpai PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pai_drv_vpai PRIVATE pai::drv_abi vpai_sim Threads::Threads)
target_compile_options(pai_drv_vpai PRIVATE -Wall -Wextra)
target_compile_definitions(pai_drv_vpai PRIVATE PAI_PROJECT_VERSION="${PROJECT_VERSION}")

# Conformance fixture (include/pai/test/pai_fixture.h) driving vpai's test hooks.
add_library(pai_fixture_vpai SHARED fixture.cpp)
set_target_properties(pai_fixture_vpai PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
target_link_libraries(pai_fixture_vpai PRIVATE pai::drv_abi)
target_compile_options(pai_fixture_vpai PRIVATE -Wall -Wextra)

install(TARGETS pai_drv_vpai pai_fixture_vpai LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/pai)
install(FILES vpai_ext.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pai/drv)
