# Encoding ids, how two endpoints settle on one, the formats and codecs a
# process registers.  Needs the interface and nothing else.
add_executable(codec_test codec_test.cpp)
target_link_libraries(codec_test PRIVATE lux::communication::codec)
add_test(NAME codec_test COMMAND codec_test)

# Message structs of a project of its own, generated for the way the built-in
# ones are.
add_subdirectory(user_msgs)

# The built-in messages from process to process in every format this build
# has (message_transport_test), and what each of them costs
# (serialization_bench: prints numbers).  The one place that needs all of it:
# the messages, the formats, and what carries them — node, whose directory
# comes after this one; a link to it is resolved when the build is generated.
set(FORMAT_LIBRARIES)
set(FORMAT_DEFINITIONS)
if(LUX_COMMUNICATION_CODEC_PROTOBUF)
    list(APPEND FORMAT_LIBRARIES lux::communication::codec_protobuf)
    list(APPEND FORMAT_DEFINITIONS LUX_HAVE_CODEC_PROTOBUF)
endif()
if(LUX_COMMUNICATION_CODEC_FLATBUFFERS)
    list(APPEND FORMAT_LIBRARIES lux::communication::codec_flatbuffers)
    list(APPEND FORMAT_DEFINITIONS LUX_HAVE_CODEC_FLATBUFFERS)
endif()

foreach(program message_transport_test serialization_bench)
    add_executable(${program} ${program}.cpp)
    target_link_libraries(${program} PRIVATE lux::communication::builtin_msgs lux::communication::node ${FORMAT_LIBRARIES})
    target_compile_definitions(${program} PRIVATE ${FORMAT_DEFINITIONS})
    target_include_directories(
        ${program}
        PRIVATE
        ${PROJECT_SOURCE_DIR}/node/pinclude         # the loopback switch
        ${PROJECT_SOURCE_DIR}/builtin_msgs/test     # samples.hpp
    )
endforeach()
if(WIN32)
    target_link_libraries(serialization_bench PRIVATE psapi)
endif()
