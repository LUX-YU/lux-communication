# Message structs of a project that needs only this component: the target
# links lux::communication::message and nothing else, so a header of it that
# needed Eigen, the built-in messages or the node library would not be found.

set(PLAIN_MSGS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_library(plain_msgs INTERFACE)
target_include_directories(plain_msgs INTERFACE ${PLAIN_MSGS_ROOT})
target_link_libraries(plain_msgs INTERFACE lux::communication::message)

lux_target_add_message_meta(
    TARGET        plain_msgs
    INCLUDE_ROOT  ${PLAIN_MSGS_ROOT}
    HEADERS       ${PLAIN_MSGS_ROOT}/plain_msgs/sample.st.h
)

add_executable(message_test message_test.cpp)
target_link_libraries(message_test PRIVATE plain_msgs)
add_test(NAME message_test COMMAND message_test)
