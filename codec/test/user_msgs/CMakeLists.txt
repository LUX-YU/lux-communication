# Messages of a project of its own, set up the way such a project would:
# what is generated for the built-in messages is generated for these by the
# same three functions, from outside the libraries that have them.
#
#   user_msgs               the structs (header-only), and their description
#   user_msgs_protobuf      the same messages as protobuf
#   user_msgs_flatbuffers   the same messages as flatbuffers
#
# The structs have a field of a type that is no message struct (GridS): each
# format gets its schema, its conversion and a line in a type table, written
# by hand.

set(USER_MSGS_ROOT    ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(USER_MSGS_HEADERS ${USER_MSGS_ROOT}/user_msgs/reading.st.h)

add_library(user_msgs INTERFACE)
target_include_directories(user_msgs INTERFACE ${USER_MSGS_ROOT})
target_link_libraries(user_msgs INTERFACE lux::communication::builtin_msgs)

lux_target_add_message_meta(
    TARGET        user_msgs
    INCLUDE_ROOT  ${USER_MSGS_ROOT}
    HEADERS       ${USER_MSGS_HEADERS}
)

add_executable(user_message_test user_message_test.cpp)
target_link_libraries(user_message_test PRIVATE user_msgs lux::communication::codec)
add_test(NAME user_message_test COMMAND user_message_test)

if(LUX_COMMUNICATION_CODEC_PROTOBUF)
    add_library(user_msgs_protobuf STATIC src/grid_pb.cpp)
    target_link_libraries(user_msgs_protobuf PUBLIC user_msgs)
    lux_target_add_protobuf_messages(
        TARGET           user_msgs_protobuf
        INCLUDE_ROOT     ${USER_MSGS_ROOT}
        HEADERS          ${USER_MSGS_HEADERS}
        REGISTER         user_msgs::registerProtobuf
        REGISTER_HEADER  user_msgs/protobuf.hpp
        SCHEMA_ROOT      ${CMAKE_CURRENT_SOURCE_DIR}/proto
        SCHEMAS          ${CMAKE_CURRENT_SOURCE_DIR}/proto/user_msgs/grid.proto
        TYPES            ${CMAKE_CURRENT_SOURCE_DIR}/protobuf_types.json
    )
    target_link_libraries(user_message_test PRIVATE user_msgs_protobuf)
    target_compile_definitions(user_message_test PRIVATE LUX_HAVE_CODEC_PROTOBUF)
endif()

if(LUX_COMMUNICATION_CODEC_FLATBUFFERS)
    add_library(user_msgs_flatbuffers STATIC)
    target_link_libraries(user_msgs_flatbuffers PUBLIC user_msgs)
    lux_target_add_flatbuffers_messages(
        TARGET           user_msgs_flatbuffers
        INCLUDE_ROOT     ${USER_MSGS_ROOT}
        HEADERS          ${USER_MSGS_HEADERS}
        REGISTER         user_msgs::registerFlatbuffers
        REGISTER_HEADER  user_msgs/flatbuffers.hpp
        SCHEMA_ROOT      ${CMAKE_CURRENT_SOURCE_DIR}/fbs
        SCHEMAS          ${CMAKE_CURRENT_SOURCE_DIR}/fbs/user_msgs/grid.fbs
        TYPES            ${CMAKE_CURRENT_SOURCE_DIR}/flatbuffers_types.json
    )
    target_link_libraries(user_message_test PRIVATE user_msgs_flatbuffers)
    target_compile_definitions(user_message_test PRIVATE LUX_HAVE_CODEC_FLATBUFFERS)
endif()
