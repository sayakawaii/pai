# OpenOLT gRPC agent on top of the northbound C API.
find_package(PkgConfig REQUIRED)
pkg_check_modules(GRPCXX REQUIRED IMPORTED_TARGET grpc++ protobuf)
find_program(PAI_PROTOC protoc REQUIRED)
find_program(PAI_GRPC_CPP_PLUGIN grpc_cpp_plugin REQUIRED)

set(PROTO_ROOT ${PROJECT_SOURCE_DIR}/third_party/voltha-protos)
set(PROTO_OUT ${CMAKE_CURRENT_BINARY_DIR}/gen)
set(PROTO_FILES
  google/api/http.proto
  google/api/annotations.proto
  voltha_protos/common.proto
  voltha_protos/ext_config.proto
  voltha_protos/extensions.proto
  voltha_protos/tech_profile.proto
  voltha_protos/openolt.proto)
pkg_get_variable(PROTOBUF_INCLUDEDIR protobuf includedir)

set(PROTO_SRCS)
foreach(proto ${PROTO_FILES})
  string(REGEX REPLACE "\\.proto$" "" stem ${proto})
  set(outs ${PROTO_OUT}/${stem}.pb.cc ${PROTO_OUT}/${stem}.pb.h)
  set(args --cpp_out=${PROTO_OUT})
  if(proto STREQUAL "voltha_protos/openolt.proto")
    list(APPEND outs ${PROTO_OUT}/${stem}.grpc.pb.cc ${PROTO_OUT}/${stem}.grpc.pb.h)
    list(APPEND args --grpc_out=${PROTO_OUT} --plugin=protoc-gen-grpc=${PAI_GRPC_CPP_PLUGIN})
  endif()
  add_custom_command(
    OUTPUT ${outs}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROTO_OUT}
    COMMAND ${PAI_PROTOC} -I${PROTO_ROOT} -I${PROTOBUF_INCLUDEDIR} ${args} ${PROTO_ROOT}/${proto}
    DEPENDS ${PROTO_ROOT}/${proto}
    COMMENT "protoc ${proto}"
    VERBATIM)
  list(FILTER outs INCLUDE REGEX "\\.cc$")
  list(APPEND PROTO_SRCS ${outs})
endforeach()

add_library(pai_openolt_proto STATIC ${PROTO_SRCS})
set_target_properties(pai_openolt_proto PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_compile_features(pai_openolt_proto PUBLIC cxx_std_17)
target_include_directories(pai_openolt_proto SYSTEM PUBLIC ${PROTO_OUT})
target_link_libraries(pai_openolt_proto PUBLIC PkgConfig::GRPCXX)

add_library(pai_openolt STATIC agent.cpp)
set_target_properties(pai_openolt PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_compile_features(pai_openolt PUBLIC cxx_std_20)
target_compile_options(pai_openolt PRIVATE -Wall -Wextra)
target_include_directories(pai_openolt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pai_openolt PUBLIC pai_openolt_proto pai::c PRIVATE pai::hostpath Threads::Threads)

add_executable(pai-openolt-agent main.cpp)
set_target_properties(pai-openolt-agent PROPERTIES CXX_SCAN_FOR_MODULES OFF
  INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
target_compile_options(pai-openolt-agent PRIVATE -Wall -Wextra)
target_link_libraries(pai-openolt-agent PRIVATE pai_openolt)
# Test client for tests/e2e/run.sh (CLIENT=openolt); not installed.
add_executable(pai-openolt-e2e e2e_client.cpp)
set_target_properties(pai-openolt-e2e PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_compile_features(pai-openolt-e2e PRIVATE cxx_std_20)
target_compile_options(pai-openolt-e2e PRIVATE -Wall -Wextra)
target_link_libraries(pai-openolt-e2e PRIVATE pai_openolt_proto Threads::Threads)

install(TARGETS pai-openolt-agent RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
