cmake_minimum_required(VERSION 3.19)
project(lux-communication)
enable_testing()

if(WIN32)
    set(CMAKE_DEBUG_POSTFIX d)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(lux-cmake-toolset CONFIG REQUIRED)

# One export macro per shared library: a library that uses another's headers
# must see that one's declarations as imported, not as its own exports.
#   node               LUX_COMMUNICATION_PUBLIC       lux/communication/visibility.h
#   builtin_msgs       LUX_BUILTIN_MSGS_PUBLIC        lux/communication/builtin_msgs/visibility.h
#   codec              LUX_CODEC_PUBLIC               lux/communication/codec/visibility.h
#   codec_protobuf     LUX_CODEC_PROTOBUF_PUBLIC      lux/communication/codec/protobuf/visibility.h
#   codec_flatbuffers  LUX_CODEC_FLATBUFFERS_PUBLIC   lux/communication/codec/flatbuffers/visibility.h
generate_visibility_header(
    ENABLE_MACRO_NAME  LUX_COMMUNICATION_LIBRARY
    PUBLIC_MACRO_NAME  LUX_COMMUNICATION_PUBLIC
    GENERATE_FILE_PATH lux/communication/visibility.h
)
generate_visibility_header(
    ENABLE_MACRO_NAME  LUX_BUILTIN_MSGS_LIBRARY
    PUBLIC_MACRO_NAME  LUX_BUILTIN_MSGS_PUBLIC
    GENERATE_FILE_PATH lux/communication/builtin_msgs/visibility.h
)
generate_visibility_header(
    ENABLE_MACRO_NAME  LUX_CODEC_LIBRARY
    PUBLIC_MACRO_NAME  LUX_CODEC_PUBLIC
    GENERATE_FILE_PATH lux/communication/codec/visibility.h
)
generate_visibility_header(
    ENABLE_MACRO_NAME  LUX_CODEC_PROTOBUF_LIBRARY
    PUBLIC_MACRO_NAME  LUX_CODEC_PROTOBUF_PUBLIC
    GENERATE_FILE_PATH lux/communication/codec/protobuf/visibility.h
)
generate_visibility_header(
    ENABLE_MACRO_NAME  LUX_CODEC_FLATBUFFERS_LIBRARY
    PUBLIC_MACRO_NAME  LUX_CODEC_FLATBUFFERS_PUBLIC
    GENERATE_FILE_PATH lux/communication/codec/flatbuffers/visibility.h
)

# For debugging purposes, set all output binaries to a common directory
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# What is in here, each a component of the package:
#
#   message              what makes a struct a message: the marks, how a
#                        marked struct becomes bytes, the CMake functions that
#                        generate its description.  Headers only.
#   builtin_msgs         the built-in message structs.  Plain C++; no
#                        serialization library.
#   codec                how a message becomes bytes for another process: the
#                        interface, and the table a program fills at run time.
#   codec_protobuf       an implementation of it: protobuf.      (option)
#   codec_flatbuffers    an implementation of it: flatbuffers.   (option)
#   node                 nodes, publishers, subscribers.  Uses codec; knows
#                        none of the formats.
#
# The formats are built and installed on demand.  A program that wants one
# links it and registers it when it starts; between the processes of one
# machine the messages travel as the structs they are, with or without.
option(LUX_COMMUNICATION_CODEC_PROTOBUF
       "Build codec_protobuf: protobuf as a wire format (needs protobuf and protoc)" ON)
option(LUX_COMMUNICATION_CODEC_FLATBUFFERS
       "Build codec_flatbuffers: flatbuffers as a wire format (needs flatbuffers and flatc)" OFF)

set(LUX_COMMUNICATION_COMPONENTS)

add_subdirectory(message)
list(APPEND LUX_COMMUNICATION_COMPONENTS message)

add_subdirectory(builtin_msgs)
list(APPEND LUX_COMMUNICATION_COMPONENTS builtin_msgs)

add_subdirectory(codec)
list(APPEND LUX_COMMUNICATION_COMPONENTS codec)
if(LUX_COMMUNICATION_CODEC_PROTOBUF)
    list(APPEND LUX_COMMUNICATION_COMPONENTS codec_protobuf)
endif()
if(LUX_COMMUNICATION_CODEC_FLATBUFFERS)
    list(APPEND LUX_COMMUNICATION_COMPONENTS codec_flatbuffers)
endif()

add_subdirectory(node)
list(APPEND LUX_COMMUNICATION_COMPONENTS node)

install_components(
    PROJECT_NAME    lux-communication
    VERSION         0.0.1
    NAMESPACE       lux::communication
    COMPONENTS      ${LUX_COMMUNICATION_COMPONENTS}
)

# ──────────────────────────────────────────────────────────────────────────────
# Packaging (CPack). Configure with -DCMAKE_INSTALL_PREFIX=/usr, then `cpack -G DEB`.
# DEB_DEPENDS lists the consumer-visible deps that SHLIBDEPS can't infer: lux-cxx
# and the transitive/public build deps (concurrentqueue is header-only + PUBLIC on
# node; the -dev packages are needed to compile against the installed headers).
# protobuf-compiler: what a project uses the installed CMake functions with, to
# generate for message structs of its own (codec_protobuf itself links libprotobuf).
# ──────────────────────────────────────────────────────────────────────────────
lux_configure_packaging(
    NAME     lux-communication
    VERSION  0.0.1
    SUMMARY  "ROS2-like communication library for the LUX project"
    VENDOR   "LUX-YU"
    CONTACT  "LUX-YU <chenhui.lux.yu@outlook.com>"
    HOMEPAGE "https://github.com/LUX-YU/lux-communication"
    DEB_DEPENDS  "lux-cxx (>= 0.0.2)" "concurrentqueue" "libeigen3-dev" "libjpeg-dev" "libprotobuf-dev" "protobuf-compiler"
    RPM_REQUIRES "lux-cxx >= 0.0.2" "concurrentqueue" "eigen3-devel" "libjpeg-devel" "protobuf-devel" "protobuf-compiler"
)
