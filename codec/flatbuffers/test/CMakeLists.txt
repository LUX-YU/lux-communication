# Every built-in message through its flatbuffers form and back; what
# registering the format gives the communication library.
add_executable(fb_conversion_test fb_conversion_test.cpp)
target_link_libraries(fb_conversion_test PRIVATE lux::communication::codec_flatbuffers)
add_test(NAME fb_conversion_test COMMAND fb_conversion_test)
# samples.hpp: one sample of each message, shared by the tests of all formats.
target_include_directories(fb_conversion_test PRIVATE ${PROJECT_SOURCE_DIR}/builtin_msgs/test)
