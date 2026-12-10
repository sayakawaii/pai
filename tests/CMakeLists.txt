find_package(GTest REQUIRED)
include(GoogleTest)

# Install into a staging prefix and build the examples against it.
add_test(NAME package_install_and_examples
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/package/run.sh ${PROJECT_BINARY_DIR})
set_tests_properties(package_install_and_examples PROPERTIES LABELS package TIMEOUT 600)

# The southbound header must stay plain C99 so any vendor toolchain can use it.
add_library(pai_c99_check OBJECT unit/c99_header_check.c)
set_target_properties(pai_c99_check PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_compile_options(pai_c99_check PRIVATE -Wall -Wextra -Werror -pedantic)
target_link_libraries(pai_c99_check PRIVATE pai::drv_abi)

add_executable(pai_unit_tests
  unit/base_test.cpp
  unit/metadata_test.cpp
  unit/async_test.cpp
  unit/context_test.cpp
  unit/abi_layout_test.cpp
  $<TARGET_OBJECTS:pai_c99_check>)
target_compile_features(pai_unit_tests PRIVATE cxx_std_26)
target_link_libraries(pai_unit_tests PRIVATE pai::core GTest::gtest_main)
gtest_discover_tests(pai_unit_tests PROPERTIES LABELS unit)

if(PAI_BUILD_VPAI)
  find_package(nlohmann_json 3.10 REQUIRED)
  add_executable(vpai_unit_tests unit/vpai_omci_codec_test.cpp unit/vpai_phy_test.cpp unit/vpai_onu_fleet_test.cpp
    ${PROJECT_SOURCE_DIR}/drivers/vpai/phy.cpp)
  set_target_properties(vpai_unit_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
  target_include_directories(vpai_unit_tests PRIVATE ${PROJECT_SOURCE_DIR}/drivers/vpai ${PROJECT_SOURCE_DIR}/include)
  target_link_libraries(vpai_unit_tests PRIVATE vpai_sim GTest::gtest_main)
  gtest_discover_tests(vpai_unit_tests PROPERTIES LABELS unit)

  add_executable(pai_conformance conformance/conformance_test.cpp conformance/report.cpp)
  set_target_properties(pai_conformance PROPERTIES OUTPUT_NAME pai-conformance)
  target_compile_features(pai_conformance PRIVATE cxx_std_26)
  target_include_directories(pai_conformance PRIVATE ${PROJECT_SOURCE_DIR}/tools/common)
  find_package(nlohmann_json 3.10 REQUIRED)
  target_link_libraries(pai_conformance PRIVATE pai::core nlohmann_json::nlohmann_json GTest::gtest)
  add_dependencies(pai_conformance pai_drv_vpai pai_fixture_vpai)
  # PAI_CONFORMANCE_DRIVER selects the driver under test; vpai loopback by default.
  target_compile_definitions(pai_conformance PRIVATE
    PAI_CONFORMANCE_DRIVER_DIR="${CMAKE_INSTALL_FULL_LIBDIR}/pai"
    PAI_PROJECT_VERSION="${PROJECT_VERSION}")
  gtest_discover_tests(pai_conformance PROPERTIES LABELS conformance TIMEOUT 120
    ENVIRONMENT "PAI_DRIVER_PATH=$<TARGET_FILE_DIR:pai_drv_vpai>")
  install(TARGETS pai_conformance RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  install(PROGRAMS ${PROJECT_SOURCE_DIR}/tools/conformance/pai-conformance-report DESTINATION ${CMAKE_INSTALL_BINDIR})
  # The discovered tests run on XGS-PON; the core tier again per technology.
  foreach(tech gpon xgpon ngpon2 50gpon)
    add_test(NAME conformance_core_${tech} COMMAND pai_conformance --gtest_filter=Core.*)
    set_tests_properties(conformance_core_${tech} PROPERTIES LABELS conformance TIMEOUT 120
      ENVIRONMENT "PAI_DRIVER_PATH=$<TARGET_FILE_DIR:pai_drv_vpai>;PAI_CONFORMANCE_TECH=${tech}")
  endforeach()
endif()

if(PAI_BUILD_VPAI)
  # The northbound C API from a plain C99 program.
  add_executable(pai_capi_test unit/capi_test.c)
  set_target_properties(pai_capi_test PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  target_compile_options(pai_capi_test PRIVATE -Wall -Wextra -Werror -pedantic)
  target_include_directories(pai_capi_test PRIVATE ${PROJECT_SOURCE_DIR}/drivers/vpai)
  target_link_libraries(pai_capi_test PRIVATE pai::c)
  add_dependencies(pai_capi_test pai_drv_vpai)
  add_test(NAME capi_loopback COMMAND pai_capi_test)
  set_tests_properties(capi_loopback PROPERTIES LABELS unit TIMEOUT 60
    ENVIRONMENT "PAI_DRIVER_PATH=$<TARGET_FILE_DIR:pai_drv_vpai>")

  if(PAI_BUILD_HOSTPATH)
    add_executable(pai_hostpath_tests unit/hostpath_test.cpp)
    set_target_properties(pai_hostpath_tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
    target_include_directories(pai_hostpath_tests PRIVATE ${PROJECT_SOURCE_DIR}/drivers/vpai)
    target_link_libraries(pai_hostpath_tests PRIVATE pai::hostpath GTest::gtest_main)
    add_dependencies(pai_hostpath_tests pai_drv_vpai)
    gtest_discover_tests(pai_hostpath_tests PROPERTIES LABELS unit
      ENVIRONMENT "PAI_DRIVER_PATH=$<TARGET_FILE_DIR:pai_drv_vpai>")
  endif()

  # Against libsaivs in the pai-saivs image, as root:
  #   docker run --rm --cap-add NET_ADMIN --device /dev/net/tun -v $PWD:/src -w /src pai-saivs \
  #     ctest --preset dev -L saivs
  if(PAI_HOSTPATH_SAI)
    add_executable(pai_saivs_tests saivs/sai_backend_test.cpp saivs/vpai_switch_test.cpp)
    set_target_properties(pai_saivs_tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
    target_include_directories(pai_saivs_tests PRIVATE ${PROJECT_SOURCE_DIR}/drivers/vpai
      ${PROJECT_SOURCE_DIR}/third_party/sai/inc ${PROJECT_SOURCE_DIR}/third_party/sai/experimental)
    target_compile_definitions(pai_saivs_tests PRIVATE PAI_VPAI_DIR="$<TARGET_FILE_DIR:pai_drv_vpai>")
    target_link_libraries(pai_saivs_tests PRIVATE pai::hostpath GTest::gtest_main)
    add_dependencies(pai_saivs_tests pai_drv_vpai)
    gtest_discover_tests(pai_saivs_tests PROPERTIES LABELS saivs RUN_SERIAL TRUE
      SKIP_REGULAR_EXPRESSION "\\[  SKIPPED")
  endif()

  if(PAI_HAVE_SAI_PON)
    add_executable(pai_sai_pon_tests sai_pon/sai_pon_test.cpp)
    set_target_properties(pai_sai_pon_tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
    target_include_directories(pai_sai_pon_tests PRIVATE
      ${PROJECT_SOURCE_DIR}/third_party/sai/inc ${PROJECT_SOURCE_DIR}/third_party/sai/experimental)
    target_link_libraries(pai_sai_pon_tests PRIVATE pai_sai_pon GTest::gtest_main)
    add_dependencies(pai_sai_pon_tests pai_drv_vpai)
    gtest_discover_tests(pai_sai_pon_tests PROPERTIES LABELS unit
      ENVIRONMENT "PAI_DRIVER_PATH=$<TARGET_FILE_DIR:pai_drv_vpai>")
  endif()

  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME capi_python_example
      COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/examples/python/pai_bringup.py)
    set_tests_properties(capi_python_example PROPERTIES LABELS unit TIMEOUT 60
      PASS_REGULAR_EXPRESSION "state O5"
      ENVIRONMENT "PAI_DRIVER_PATH=$<TARGET_FILE_DIR:pai_drv_vpai>;PAI_C_LIBRARY=$<TARGET_FILE:pai_c>")
  endif()
endif()

if(PAI_HAVE_OPENOLT AND PAI_BUILD_VPAI)
  add_executable(pai_openolt_tests openolt/agent_test.cpp)
  set_target_properties(pai_openolt_tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
  target_include_directories(pai_openolt_tests PRIVATE ${PROJECT_SOURCE_DIR}/drivers/vpai)
  target_link_libraries(pai_openolt_tests PRIVATE pai_openolt GTest::gtest_main)
  add_dependencies(pai_openolt_tests pai_drv_vpai)
  gtest_discover_tests(pai_openolt_tests PROPERTIES LABELS openolt
    ENVIRONMENT "PAI_DRIVER_PATH=$<TARGET_FILE_DIR:pai_drv_vpai>")

  if(TARGET pai_drv_openolt AND TARGET pai_conformance)
    add_test(NAME openolt_driver_conformance
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/openolt/driver_conformance.sh $<TARGET_FILE:pai-openolt-agent>
              $<TARGET_FILE_DIR:pai_drv_vpai> $<TARGET_FILE:pai_drv_openolt> $<TARGET_FILE:pai_conformance>)
    set_tests_properties(openolt_driver_conformance PROPERTIES LABELS openolt TIMEOUT 120)
  endif()
endif()

if(PAI_BUILD_TOOLS AND PAI_BUILD_VPAI)
  add_test(NAME paictl_loopback_bringup
    COMMAND paictl bringup --driver $<TARGET_FILE:pai_drv_vpai> -c transport=loopback -c omci.format=g988 -c loopback.onus=64
            -c loopback.pons=2 --pons 2 --onus 64 --timeout 60 --mib-upload --fault-test)
  set_tests_properties(paictl_loopback_bringup PROPERTIES LABELS tool TIMEOUT 120)
  add_test(NAME paictl_loopback_warm_restart
    COMMAND paictl bringup --driver $<TARGET_FILE:pai_drv_vpai> -c transport=loopback -c loopback.onus=32
            -c loopback.pons=2 -c loopback.persist=1 -c olt_id=paictl-warm
            -c pai.state_path=${CMAKE_CURRENT_BINARY_DIR}/paictl-warm.state.json
            --pons 2 --onus 32 --timeout 60 --keepalive-ms 200 --protection-test --warm-restart-test)
  set_tests_properties(paictl_loopback_warm_restart PROPERTIES LABELS tool TIMEOUT 120)
  add_test(NAME paictl_loopback_multi_olt
    COMMAND paictl bringup --driver $<TARGET_FILE:pai_drv_vpai> --olt-ids paictl-multi-a,paictl-multi-b
            -c transport=loopback -c loopback.onus=16 -c loopback.pons=2 -c loopback.persist=1
            --pons 2 --onus 16 --timeout 60 --keepalive-ms 200 --fault-test --protection-test --warm-restart-test)
  set_tests_properties(paictl_loopback_multi_olt PROPERTIES LABELS tool TIMEOUT 120)

  add_test(NAME e2e_onusim_1024
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/e2e/run.sh)
  set_tests_properties(e2e_onusim_1024 PROPERTIES LABELS e2e TIMEOUT 1200 SKIP_RETURN_CODE 77)
endif()
