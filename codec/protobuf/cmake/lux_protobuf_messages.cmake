# Message structs as protobuf (component lux::communication::codec_protobuf).
#
# For message structs marked as msg_meta.hpp says, this generates — when the
# project is built, from the structs themselves — their .proto files, the
# classes protoc makes of those, the conversions between struct and class, and
# a function that hands all of it to the communication library:
#
#     lux_target_add_protobuf_messages(
#         TARGET           <target>          # a library; what is generated is compiled into it
#         INCLUDE_ROOT     <dir>             # what the message headers are included relative to
#         HEADERS          <header> ...      # those with LUX_MSG_STRUCT in them
#         REGISTER         <ns::function>    # the function to generate: void ns::function()
#         [REGISTER_HEADER <path>]           # a header to generate that declares it, e.g. my/msgs/protobuf.hpp
#         [BIND_ONLY]                        # see below: for a library with a registration function of its own
#         [SCHEMA_ROOT     <dir>]            # hand-written .proto files, for the types the structs are
#         [SCHEMAS         <file> ...]       #   built from that are no message structs themselves
#         [TYPES           <file.json> ...]  # which messages those types are; and the tables of other sets
#         [EXPORT_MACRO    <MACRO>]          # when <target> is a shared library: what marks its exported
#         [EXPORT_HEADER   <header>]         #   symbols, and the header that defines it
#         [OUTPUT_DIR      <dir>]            # default: <binary dir>/lux_messages/<target>/protobuf
#     )
#
# A program then calls ns::function() once, before it creates its endpoints:
# protobuf is registered, and the messages have their protobuf codecs.
#
# With BIND_ONLY the generated function gives the messages their codecs and does
# not register the format: for a library that has a registration function of
# its own, written by hand, which calls registerProtobuf() and then this one.
#
# The built-in messages are generated with this same function (and are known
# to every other set: a struct may have fields of their types).  What a set
# adds of its own:
#
#   A type that is no message struct — a class of yours with data only code
#   can describe — needs three things written by hand: its .proto (SCHEMAS),
#   its conversion (protobuf/converter.hpp: declared in a header of yours with
#   LUX_PROTOBUF_CONVERTER, defined in a source of <target>), and a line in a
#   type table (TYPES):
#
#       { "types": { "my::Grid": { "proto": "my.msgs.Grid", "file": "my/msgs/grid.proto",
#                                  "header": "my/msgs/grid_pb.hpp" } } }
#
#   keyed by the C++ type as the reflection generator spells it; "header" is
#   the one that declares the conversion, as the generated code includes it.
#
# A field may be a number, a std::string, an enum or a struct of the set, a
# type of a type table, or a std::vector or std::array of the latter two but
# for enums (both are repeated fields).  What is not is said when the project
# is built, before anything is generated.
#
# Below <OUTPUT_DIR>:
#   proto/                 the generated .proto files            (install them for others to import)
#   include/               <message>.pb.h, <message>.pb_conv.h (the conversions), the REGISTER_HEADER
#                                                                (install; <target> has it in its interface)
#                          — and protoc's <message>.pb.cc beside them, compiled into <target>:
#                          leave those out when installing (install(DIRECTORY ... PATTERN "*.cc" EXCLUDE))
#   protobuf_types.json    the type table of this set, with those it was given: for the TYPES of a set
#                          whose structs have fields of this one's
#
# Needs protoc, and lux-cxx's reflection generator, when the project is built.

include_guard(GLOBAL)

if(NOT COMMAND _lux_message_scan)
    include_component_cmake_scripts(lux::communication::message)
endif()

# The steps every format takes are in lux_message_codegen.cmake (component
# message); what is protobuf's own is here.
function(lux_target_add_protobuf_messages)
    _lux_message_format_begin(lux_target_add_protobuf_messages protobuf SCHEMA_ROOT SCHEMAS ${ARGN})

    # protoc comes with the protobuf package (whose targets are known only in
    # the directories that looked for it).
    # Only that one: a protoc found elsewhere may be of another version than
    # the libprotobuf the classes are compiled against.
    if(NOT TARGET protobuf::protoc)
        find_package(Protobuf CONFIG QUIET)
        if(NOT Protobuf_FOUND)
            find_package(Protobuf QUIET)
        endif()
    endif()
    if(NOT TARGET protobuf::protoc)
        message(FATAL_ERROR "lux_target_add_protobuf_messages: protoc (protobuf::protoc, of the protobuf "
                            "package the library is linked with) was not found")
    endif()
    set(protoc protobuf::protoc)

    # ── Which C++ type is which message; what the templates are told ──

    # A struct is a message in the .proto of its header; an enum nested in a
    # message is named after it (Navsat.Status).
    _lux_message_format_types(
        FORMAT        protobuf
        SCHEMA_DIR    proto
        BUILTIN_TABLE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/protobuf_types.json"
        BUILTIN_ASSET lux::communication::codec_protobuf protos
        SECTIONS      types
        STRUCT        [=[{ "proto": "@message@", "file": "@stem@.proto", "header": "@stem@.pb_conv.h" }]=]
        ENUM          [=[{ "proto": "@package@.@dotted@", "file": "@stem@.proto", "enum": true }]=]
        INCLUDE       [=[#include "@stem@.pb_conv.h"
]=]
        BINDING       [=[        ::lux::communication::codec::bindProtobuf<::@type@>("@message@")]=]
        FILE_FIELDS   proto=@stem@.proto pb_header=@stem@.pb.h pb_conv_header=@stem@.pb_conv.h
        CONVERTER     src/@stem@.pb_conv.cpp
    )

    # ── From the structs: .proto files and conversions ──

    _lux_message_format_job(protobuf
        "proto|${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.proto.inja|proto|.proto"
        "converter_header|${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.pb_conv.h.inja|include|.pb_conv.h"
        "converter|${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.pb_conv.cpp.inja|src|.pb_conv.cpp"
    )

    # ── From the .proto files: the classes ──

    _lux_message_format_schemas(lux_target_add_protobuf_messages SCHEMA_ROOT proto .proto)

    set(protoc_arguments "")
    foreach(root IN LISTS schema_roots)
        list(APPEND protoc_arguments "-I=${root}")
    endforeach()
    if(ARGS_EXPORT_MACRO)
        list(APPEND protoc_arguments "--cpp_out=dllexport_decl=${ARGS_EXPORT_MACRO}:${out}/include")
    else()
        list(APPEND protoc_arguments "--cpp_out=${out}/include")
    endif()
    file(MAKE_DIRECTORY "${out}/include" "${out}/proto")

    set(classes "")
    foreach(proto IN LISTS schemas)
        string(REPLACE "|" ";" parts "${proto}")
        list(GET parts 0 root)
        list(GET parts 1 relative)
        set(patch "")
        if(ARGS_EXPORT_MACRO)
            # The classes are marked with the macro: their header has to know it.
            set(patch COMMAND ${CMAKE_COMMAND} "-DHEADER=${out}/include/${relative}.pb.h" "-DINCLUDE=${ARGS_EXPORT_HEADER}"
                              -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/insert_include.cmake")
        endif()
        add_custom_command(
            OUTPUT  "${out}/include/${relative}.pb.cc" "${out}/include/${relative}.pb.h"
            COMMAND ${protoc} ${protoc_arguments} "${root}/${relative}.proto"
            ${patch}
            # Any of the set's files may be imported by this one.
            DEPENDS ${schema_list}
            COMMENT "Generating C++ from ${relative}.proto"
            VERBATIM
        )
        list(APPEND classes "${out}/include/${relative}.pb.cc")
    endforeach()

    # ── The function that hands the messages to the communication library ──

    _lux_message_format_register(
        FUNCTION      lux_target_add_protobuf_messages
        FORMAT        protobuf
        FORMAT_HEADER lux/communication/codec/protobuf.hpp
        REGISTER_CALL registerProtobuf
        COMPONENT     lux::communication::codec_protobuf
        SOURCES       ${converters} ${classes}
    )
endfunction()
