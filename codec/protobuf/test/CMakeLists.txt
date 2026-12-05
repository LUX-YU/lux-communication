# Every built-in message through its protobuf form and back; what registering
# the format gives the communication library.
add_executable(conversion_test conversion_test.cpp)
target_link_libraries(conversion_test PRIVATE lux::communication::codec_protobuf)
add_test(NAME conversion_test COMMAND conversion_test)
# samples.hpp: one sample of each message, shared by the tests of all formats.
target_include_directories(conversion_test PRIVATE ${PROJECT_SOURCE_DIR}/builtin_msgs/test)
