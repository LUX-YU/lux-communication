# codec: how a message becomes bytes for another process.
#
#   codec                the interface, and the table a program fills at run
#                        time.  What carries the messages (node) links this
#                        and none of the formats.
#   codec_protobuf       an implementation: protobuf.     LUX_COMMUNICATION_CODEC_PROTOBUF
#   codec_flatbuffers    an implementation: flatbuffers.  LUX_COMMUNICATION_CODEC_FLATBUFFERS
#
# An implementation is built and installed when its option is on, and is a
# library of its own: a program that wants the format links it and registers
# it (registerProtobuf(), registerFlatbuffers()).  Each brings the schemas
# and conversions of the types every message is built from, written by hand,
# and generates the rest from the message structs when the library is built
# (the CMake functions in its cmake/ directory, which a project with messages
# of its own calls the same way).

add_component(
    COMPONENT_NAME  codec
    NAMESPACE       lux::communication
    SOURCE_FILES    ${CMAKE_CURRENT_SOURCE_DIR}/src/Registry.cpp
)

component_include_directories(
    codec
    BUILD_TIME_EXPORT
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${LUX_GENERATE_HEADER_DIR}
    INSTALL_TIME
        include
)

target_compile_definitions(
    codec
    PRIVATE
        LUX_CODEC_LIBRARY
)

# lux::cxx::type_name: what a C++ type is known by in the table.
find_package(lux-cxx REQUIRED COMPONENTS compile_time)
target_link_libraries(codec PUBLIC lux::cxx::compile_time)
component_add_transitive_commands(
    codec
    "find_package(lux-cxx REQUIRED COMPONENTS compile_time)"
)

# One switch for the tests of the interface and of every implementation.
set(ENABLE_CODEC_TEST ON CACHE BOOL "Enable codec test")

if(LUX_COMMUNICATION_CODEC_PROTOBUF)
    add_subdirectory(protobuf)
endif()

if(LUX_COMMUNICATION_CODEC_FLATBUFFERS)
    add_subdirectory(flatbuffers)
endif()

if(ENABLE_CODEC_TEST)
    add_subdirectory(test)
endif()
