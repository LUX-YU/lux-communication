# message: what makes a C++ struct a message, and nothing else.  Headers and
# CMake functions only — no library to link, no dependency:
#
#   msg_meta.hpp       the marks on a struct (LUX_MSG_STRUCT, LUX_MSG_FIELD ...)
#   hooks.hpp          the functions a message type is found by (ADL), as concepts
#   native.hpp         a described struct as bytes for another process of the
#                      same machine: its own bytes, or field by field
#   native_eigen.hpp   the same for members that are Eigen types (optional:
#                      only then is Eigen needed)
#   cmake/             lux_target_add_message_meta(): generates <name>.meta.h
#                      for a struct header — the message's name and its fields
#                      — and what the wire formats share when they generate
#                      from the same headers (codec/)
#
# A project with message structs of its own needs this component and no
# other: the built-in messages (builtin_msgs) are one user of it among others.
#
# Generating needs lux-cxx's reflection generator when the project is built;
# what is built needs nothing of lux-cxx.

add_interface_component(
    COMPONENT_NAME  message
    NAMESPACE       lux::communication
)

component_include_directories(
    message
    BUILD_TIME_EXPORT
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    INSTALL_TIME
        include
)

# Installed, so that a project with message structs of its own generates for
# them the same way.
component_add_cmake_scripts(
    message
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/lux_message_codegen.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.meta.h.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/message.validation.json.inja
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/scalar_types.json
)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/lux_message_codegen.cmake)

set(ENABLE_MESSAGE_TEST ON CACHE BOOL "Enable the message component's test")
if(ENABLE_MESSAGE_TEST)
    add_subdirectory(test)
endif()
