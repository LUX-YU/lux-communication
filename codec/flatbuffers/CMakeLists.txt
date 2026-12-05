# codec_flatbuffers: flatbuffers, as an implementation of the codec interface.
#
#   written by hand       the .fbs files and conversions of the types every
#                         message is built from: the Eigen aliases, images
#                         (fbs/, include/.../flatbuffers/converter.hpp, src/)
#   generated             from the message structs, when this library is
#                         built: their .fbs files, the conversions, and what
#                         binds them (cmake/lux_flatbuffers_messages.cmake —
#                         the function a project calls for message structs of
#                         its own)
#   registerFlatbuffers() what a program calls to have the format
#
# Links flatbuffers, and builtin_msgs for the structs; node links neither
# this nor flatbuffers.

# The library, and flatc: both come with the package.
find_package(flatbuffers CONFIG REQUIRED)
if(TARGET flatbuffers::flatbuffers)
    set(FLATBUFFERS_LIBRARY flatbuffers::flatbuffers)
else()
    set(FLATBUFFERS_LIBRARY flatbuffers::flatbuffers_shared)
endif()

add_component(
    COMPONENT_NAME  codec_flatbuffers
    NAMESPACE       lux::communication
    SOURCE_FILES    ${CMAKE_CURRENT_SOURCE_DIR}/src/register.cpp
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/leaf.cpp
)

component_include_directories(
    codec_flatbuffers
    BUILD_TIME_EXPORT
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    INSTALL_TIME
        include
)

component_add_internal_dependencies(
    codec_flatbuffers
    lux::communication::codec
    lux::communication::builtin_msgs
)

target_link_libraries(
    codec_flatbuffers
    PUBLIC
        ${FLATBUFFERS_LIBRARY}
)

component_add_transitive_commands(
    codec_flatbuffers
    "find_package(flatbuffers CONFIG REQUIRED)"
)

target_compile_definitions(
    codec_flatbuffers
    PRIVATE
        LUX_CODEC_FLATBUFFERS_LIBRARY
)

# ── The built-in messages ────────────────────────────────────────────────────

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/lux_flatbuffers_messages.cmake)

get_property(BUILTIN_MSGS_ROOT            GLOBAL PROPERTY LUX_BUILTIN_MSGS_ROOT)
get_property(BUILTIN_MSGS_MESSAGE_HEADERS GLOBAL PROPERTY LUX_BUILTIN_MSGS_MESSAGE_HEADERS)

set(SCHEMA_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/fbs)
set(FBS_DIR  ${SCHEMA_ROOT}/lux/communication/builtin_msgs)
set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

lux_target_add_flatbuffers_messages(
    BUILTIN
    TARGET          codec_flatbuffers
    INCLUDE_ROOT    ${BUILTIN_MSGS_ROOT}
    HEADERS         ${BUILTIN_MSGS_MESSAGE_HEADERS}
    REGISTER        lux::communication::codec::detail::bindBuiltinFlatbuffersMessages
    SCHEMA_ROOT     ${SCHEMA_ROOT}
    SCHEMAS         ${FBS_DIR}/common_msgs/matrix3.fbs
                    ${FBS_DIR}/common_msgs/matrix4.fbs
                    ${FBS_DIR}/common_msgs/matrixn.fbs
                    ${FBS_DIR}/common_msgs/vector2.fbs
                    ${FBS_DIR}/common_msgs/vector3.fbs
                    ${FBS_DIR}/common_msgs/vector4.fbs
                    ${FBS_DIR}/common_msgs/vector5.fbs
                    ${FBS_DIR}/common_msgs/vectorn.fbs
                    ${FBS_DIR}/geometry_msgs/quaternion.fbs
                    ${FBS_DIR}/sensor_msgs/image.fbs
    TYPES           ${CMAKE_CURRENT_SOURCE_DIR}/cmake/builtin_types.json
    EXPORT_MACRO    LUX_CODEC_FLATBUFFERS_PUBLIC
    EXPORT_HEADER   lux/communication/codec/flatbuffers/visibility.h
    OUTPUT_DIR      ${GENERATED_DIR}
)

# ── For others ───────────────────────────────────────────────────────────────

# What a set of messages elsewhere in this build is told about the built-in
# ones (an installed one finds the same next to the scripts and in the assets).
set_property(GLOBAL PROPERTY LUX_CODEC_FLATBUFFERS_TYPES        "${GENERATED_DIR}/flatbuffers_types.json")
set_property(GLOBAL PROPERTY LUX_CODEC_FLATBUFFERS_SCHEMA_ROOTS "${SCHEMA_ROOT};${GENERATED_DIR}/fbs")

# The CMake function, with its templates and tables.
component_add_cmake_scripts(
    codec_flatbuffers
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/lux_flatbuffers_messages.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.fbs.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.fb_conv.h.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.fb_conv.cpp.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/fbs_fingerprints.cmake
    ${GENERATED_DIR}/flatbuffers_types.json
)

# The .fbs files, written and generated: for other .fbs files to include.
component_add_assets(
    codec_flatbuffers
    fbs
    ${SCHEMA_ROOT}
    ${GENERATED_DIR}/fbs
)

# What flatc generated, and the declarations of the conversions.
install(
    DIRECTORY   ${GENERATED_DIR}/include/
    DESTINATION include
)

if(ENABLE_CODEC_TEST)
    add_subdirectory(test)
endif()
