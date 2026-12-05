# builtin_msgs: the built-in message structs (*.st.h), and what images need
# (reading image files: stb, and libjpeg-turbo where it is found).
#
# Plain C++ to work with: they need Eigen and no serialization library, and
# travel between the processes of one machine as the bytes they are.  How they
# become a portable wire format is the business of that format (codec/), for
# programs that want one; nothing here knows of any.
#
# A struct says what message it is with the marks of message/msg_meta.hpp
# (component message).  What the libraries that carry it need to know of it —
# the message's name, its fields — is generated from the struct when this
# library is built (<name>.meta.h, see message/cmake/lux_message_codegen.cmake)
# and installed with the headers.  That needs lux-cxx's reflection generator
# at build time; the library that comes out needs nothing of lux-cxx.

# stb_image is vendored under third_party/stb (bundled single-header — no external dependency,
# always-available fallback decoder for JPEG/PNG/BMP/...).
# libjpeg-turbo is OPTIONAL: when present, ImageS decodes JPEG with it (bit-identical to OpenCV
# cv::imread); otherwise JPEG falls back to the bundled stb_image decoder.
find_package(JPEG QUIET)
find_package(Eigen3 CONFIG REQUIRED)

add_component(
    COMPONENT_NAME  builtin_msgs
    NAMESPACE       lux::communication
    SOURCE_FILES    ${CMAKE_CURRENT_SOURCE_DIR}/src/sensor_msgs/image.cpp
)

component_include_directories(
    builtin_msgs
    BUILD_TIME_EXPORT
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${LUX_GENERATE_HEADER_DIR}
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
    INSTALL_TIME
        include
)

target_link_libraries(
    builtin_msgs
    PUBLIC
        Eigen3::Eigen
)

# message: the marks on the structs, and how they become bytes.
component_add_internal_dependencies(
    builtin_msgs
    lux::communication::message
)

target_compile_definitions(
    builtin_msgs
    PRIVATE
        LUX_BUILTIN_MSGS_LIBRARY
)

component_add_transitive_commands(
    builtin_msgs
    "find_package(Eigen3 CONFIG REQUIRED)"
)

# Optional libjpeg-turbo: enable the high-fidelity JPEG path only when JPEG was found at
# configure time. Absent -> ImageS silently uses the bundled stb_image JPEG decoder.
if(JPEG_FOUND)
    target_link_libraries(builtin_msgs PRIVATE JPEG::JPEG)
    target_compile_definitions(builtin_msgs PRIVATE LUX_HAVE_LIBJPEG)
    component_add_transitive_commands(builtin_msgs "find_package(JPEG REQUIRED)")
    message(STATUS "builtin_msgs: libjpeg-turbo found -> ImageS uses libjpeg for JPEG (cv::imread-aligned)")
else()
    message(STATUS "builtin_msgs: libjpeg not found -> ImageS JPEG decode falls back to bundled stb_image")
endif()

# ── What the structs say of themselves ───────────────────────────────────────

# (lux_target_add_message_meta() is the component message's, as for any
# project with message structs of its own.)

# The headers whose structs are messages.  (The others are aliases of Eigen
# types, and ImageS, which has code of its own.)
set(BUILTIN_MSGS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(BUILTIN_MSGS_DIR  ${BUILTIN_MSGS_ROOT}/lux/communication/builtin_msgs)
set(BUILTIN_MSGS_MESSAGE_HEADERS
    ${BUILTIN_MSGS_DIR}/common_msgs/timestamp.st.h
    ${BUILTIN_MSGS_DIR}/geometry_msgs/accel.st.h
    ${BUILTIN_MSGS_DIR}/geometry_msgs/pose.st.h
    ${BUILTIN_MSGS_DIR}/geometry_msgs/pose_stamped.st.h
    ${BUILTIN_MSGS_DIR}/geometry_msgs/transform.st.h
    ${BUILTIN_MSGS_DIR}/geometry_msgs/transform_stamped.st.h
    ${BUILTIN_MSGS_DIR}/geometry_msgs/twist.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/camera_parameters.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/image_group_stamped.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/image_stamped.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/imu.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/imu_parameters.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/imu_stamped.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/navsat.st.h
    ${BUILTIN_MSGS_DIR}/sensor_msgs/navsat_stamped.st.h
)
# For the wire formats, which generate from the same headers (codec/).
set_property(GLOBAL PROPERTY LUX_BUILTIN_MSGS_ROOT            "${BUILTIN_MSGS_ROOT}")
set_property(GLOBAL PROPERTY LUX_BUILTIN_MSGS_MESSAGE_HEADERS "${BUILTIN_MSGS_MESSAGE_HEADERS}")

set(BUILTIN_MSGS_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
lux_target_add_message_meta(
    TARGET        builtin_msgs
    INCLUDE_ROOT  ${BUILTIN_MSGS_ROOT}
    HEADERS       ${BUILTIN_MSGS_MESSAGE_HEADERS}
    OUTPUT_DIR    ${BUILTIN_MSGS_GENERATED_DIR}
)

install(
    DIRECTORY   ${BUILTIN_MSGS_GENERATED_DIR}/include/
    DESTINATION include
)

set(ENABLE_BUILTIN_MSGS_TEST ON CACHE BOOL "Enable builtin message test")
if(ENABLE_BUILTIN_MSGS_TEST)
    add_subdirectory(test)
endif()
