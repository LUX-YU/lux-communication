# codec_protobuf: protobuf, as an implementation of the codec interface.
#
#   written by hand    the .proto files and conversions of the types every
#                      message is built from: the Eigen aliases, images
#                      (proto/, src/)
#   generated          from the message structs, when this library is built:
#                      their .proto files, the conversions, and what binds
#                      them (cmake/lux_protobuf_messages.cmake — the function
#                      a project calls for message structs of its own)
#   registerProtobuf() what a program calls to have the format
#
# Links protobuf, and builtin_msgs for the structs; node links neither this
# nor protobuf.

# protobuf's own package file says what else a program that uses its classes
# links (abseil, since protobuf 22); the module CMake brings does not.  Older
# installations have only the module.
find_package(Protobuf CONFIG QUIET)
if(NOT Protobuf_FOUND)
    find_package(Protobuf REQUIRED)
endif()

add_component(
    COMPONENT_NAME  codec_protobuf
    NAMESPACE       lux::communication
    SOURCE_FILES    ${CMAKE_CURRENT_SOURCE_DIR}/src/register.cpp
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/fixed_eigen.cpp
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/common_msgs/matrixn.cpp
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/common_msgs/vectorn.cpp
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/sensor_msgs/image.cpp
)

component_include_directories(
    codec_protobuf
    BUILD_TIME_EXPORT
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    INSTALL_TIME
        include
)

component_add_internal_dependencies(
    codec_protobuf
    lux::communication::codec
    lux::communication::builtin_msgs
)

target_link_libraries(
    codec_protobuf
    PUBLIC
        protobuf::libprotobuf
)

component_add_transitive_commands(
    codec_protobuf
    "find_package(Protobuf CONFIG QUIET)"
    "find_package(Protobuf REQUIRED)"
)

target_compile_definitions(
    codec_protobuf
    PRIVATE
        LUX_CODEC_PROTOBUF_LIBRARY
)

# ── The built-in messages ────────────────────────────────────────────────────

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/lux_protobuf_messages.cmake)

get_property(BUILTIN_MSGS_ROOT            GLOBAL PROPERTY LUX_BUILTIN_MSGS_ROOT)
get_property(BUILTIN_MSGS_MESSAGE_HEADERS GLOBAL PROPERTY LUX_BUILTIN_MSGS_MESSAGE_HEADERS)

set(SCHEMA_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(PROTO_DIR  ${SCHEMA_ROOT}/lux/communication/builtin_msgs)
set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

lux_target_add_protobuf_messages(
    BUILTIN
    TARGET          codec_protobuf
    INCLUDE_ROOT    ${BUILTIN_MSGS_ROOT}
    HEADERS         ${BUILTIN_MSGS_MESSAGE_HEADERS}
    REGISTER        lux::communication::codec::detail::bindBuiltinProtobufMessages
    SCHEMA_ROOT     ${SCHEMA_ROOT}
    SCHEMAS         ${PROTO_DIR}/common_msgs/matrix3.proto
                    ${PROTO_DIR}/common_msgs/matrix4.proto
                    ${PROTO_DIR}/common_msgs/matrixn.proto
                    ${PROTO_DIR}/common_msgs/vector2.proto
                    ${PROTO_DIR}/common_msgs/vector3.proto
                    ${PROTO_DIR}/common_msgs/vector4.proto
                    ${PROTO_DIR}/common_msgs/vector5.proto
                    ${PROTO_DIR}/common_msgs/vectorn.proto
                    ${PROTO_DIR}/geometry_msgs/quaternion.proto
                    ${PROTO_DIR}/sensor_msgs/image.proto
    TYPES           ${CMAKE_CURRENT_SOURCE_DIR}/cmake/builtin_types.json
    EXPORT_MACRO    LUX_CODEC_PROTOBUF_PUBLIC
    EXPORT_HEADER   lux/communication/codec/protobuf/visibility.h
    OUTPUT_DIR      ${GENERATED_DIR}
)

# ── For others ───────────────────────────────────────────────────────────────

# What a set of messages elsewhere in this build is told about the built-in
# ones (an installed one finds the same next to the scripts and in the assets).
set_property(GLOBAL PROPERTY LUX_CODEC_PROTOBUF_TYPES        "${GENERATED_DIR}/protobuf_types.json")
set_property(GLOBAL PROPERTY LUX_CODEC_PROTOBUF_SCHEMA_ROOTS "${SCHEMA_ROOT};${GENERATED_DIR}/proto")

# The CMake functions, with their templates and tables.
component_add_cmake_scripts(
    codec_protobuf
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/lux_protobuf_messages.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.proto.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.pb_conv.h.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.pb_conv.cpp.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/insert_include.cmake
    ${GENERATED_DIR}/protobuf_types.json
)

# The .proto files, written and generated: for other .proto files to import.
component_add_assets(
    codec_protobuf
    protos
    ${SCHEMA_ROOT}
    ${GENERATED_DIR}/proto
)

# The classes protoc generated, and nothing of what they were compiled from.
install(
    DIRECTORY   ${GENERATED_DIR}/include/
    DESTINATION include
    PATTERN     "*.cc" EXCLUDE
)

if(ENABLE_CODEC_TEST)
    add_subdirectory(test)
endif()
