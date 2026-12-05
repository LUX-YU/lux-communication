# Message structs as flatbuffers (component lux::communication::codec_flatbuffers).
#
# For message structs marked as msg_meta.hpp says, this generates — when the
# project is built, from the structs themselves — their .fbs files, what flatc
# makes of those, the conversions between struct and table, and a function
# that hands all of it to the communication library:
#
#     lux_target_add_flatbuffers_messages(
#         TARGET           <target>          # a library; what is generated is compiled into it
#         INCLUDE_ROOT     <dir>             # what the message headers are included relative to
#         HEADERS          <header> ...      # those with LUX_MSG_STRUCT in them
#         REGISTER         <ns::function>    # the function to generate: void ns::function()
#         [REGISTER_HEADER <path>]           # a header to generate that declares it, e.g. my/msgs/flatbuffers.hpp
#         [BIND_ONLY]                        # see below: for a library with a registration function of its own
#         [SCHEMA_ROOT     <dir>]            # hand-written .fbs files, for the types the structs are
#         [SCHEMAS         <file> ...]       #   built from that are no message structs themselves
#         [TYPES           <file.json> ...]  # which flatbuffers types those are; and the tables of other sets
#         [EXPORT_MACRO    <MACRO>]          # when <target> is a shared library: what marks its exported
#         [EXPORT_HEADER   <header>]         #   symbols, and the header that defines it
#         [OUTPUT_DIR      <dir>]            # default: <binary dir>/lux_messages/<target>/flatbuffers
#     )
#
# A program then calls ns::function() once, before it creates its endpoints:
# flatbuffers is registered, and the messages have their flatbuffers codecs.
#
# With BIND_ONLY the generated function gives the messages their codecs and does
# not register the format: for a library that has a registration function of
# its own, written by hand, which calls registerFlatbuffers() and then this one.
#
# The schema of a header's messages has the namespace of the structs with
# `fbs` added: my::msgs::ReadingS is the table my.msgs.fbs.Reading (in C++,
# my::msgs::fbs::Reading).
#
# The built-in messages are generated with this same function (and are known
# to every other set: a struct may have fields of their types).  What a set
# adds of its own:
#
#   A type that is no message struct needs three things written by hand: its
#   .fbs (SCHEMAS), its conversion (flatbuffers/converter.hpp: for a table,
#   declared in a header of yours with LUX_FLATBUFFERS_CONVERTER and defined in
#   a source of <target>; for a flatbuffers struct, a specialisation written
#   out), and a line in a type table (TYPES):
#
#       { "types": { "my::Grid": { "fbs": "my.msgs.fbs.Grid", "file": "my/msgs/grid.fbs",
#                                  "header": "my/msgs/grid_fb.hpp" } } }
#
#   keyed by the C++ type as the reflection generator spells it; "header" is
#   where the specialisation is, and `"struct": true` says that the type is a
#   flatbuffers struct rather than a table.
#
# A field may be a number, a std::string, an enum or a struct of the set, a
# type of a type table, or a std::vector or std::array of the latter two but
# for enums (both are vectors of the schema).  What is not is said when the
# project is built, before anything is generated.
#
# Below <OUTPUT_DIR>:
#   fbs/                      the generated .fbs files           (install them for others to include)
#   include/                  <message>.fbs.h (flatc), <message>.fb_conv.h (the conversions), the
#                             REGISTER_HEADER                    (install; <target> has it in its interface)
#   src/fbs_fingerprints.h    for the sources of <target>: a fingerprint of every schema file
#   flatbuffers_types.json    the type table of this set, with those it was given: for the TYPES of a
#                             set whose structs have fields of this one's
#
# Needs flatc, and lux-cxx's reflection generator, when the project is built.

include_guard(GLOBAL)

if(NOT COMMAND _lux_message_scan)
    include_component_cmake_scripts(lux::communication::message)
endif()

# The depfile of the fingerprints (below) names files by their full paths;
# taken as they are.  A function keeps the policies it was defined with.
if(POLICY CMP0116)
    cmake_policy(SET CMP0116 NEW)
endif()

# The steps every format takes are in lux_message_codegen.cmake (component
# message); what is flatbuffers' own is here.
function(lux_target_add_flatbuffers_messages)
    _lux_message_format_begin(lux_target_add_flatbuffers_messages flatbuffers SCHEMA_ROOT SCHEMAS ${ARGN})

    # flatc comes with the flatbuffers package (whose targets are known only
    # in the directories that looked for it).
    if(NOT TARGET flatbuffers::flatc)
        find_package(flatbuffers CONFIG QUIET)
    endif()
    if(NOT TARGET flatbuffers::flatc)
        message(FATAL_ERROR "lux_target_add_flatbuffers_messages: flatc was not found (the target flatbuffers::flatc)")
    endif()

    # ── Which C++ type is which flatbuffers type; what the templates are told ──

    # A struct is a table in the .fbs of its header, in the namespace of the
    # struct with `fbs` added.  Flatbuffers has no enums inside tables: the
    # one of message Navsat that is called Status is NavsatStatus.
    _lux_message_format_types(
        FORMAT        flatbuffers
        SCHEMA_DIR    fbs
        BUILTIN_TABLE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/flatbuffers_types.json"
        BUILTIN_ASSET lux::communication::codec_flatbuffers fbs
        SECTIONS      types
        STRUCT        [=[{ "fbs": "@package@.fbs.@name@", "file": "@stem@.fbs", "header": "@stem@.fb_conv.h" }]=]
        ENUM          [=[{ "fbs": "@package@.fbs.@joined@", "name": "@joined@", "file": "@stem@.fbs", "header": "@stem@.fb_conv.h", "enum": true }]=]
        INCLUDE       [=[#include "@stem@.fb_conv.h"
]=]
        BINDING       [=[        ::lux::communication::codec::bindFlatbuffers<::@type@>(
            "@message@", ::lux::communication::codec::fbs_fingerprint::@schema@)]=]
        FILE_FIELDS   fbs_package=@package@.fbs fbs=@stem@.fbs fbs_header=@stem@.fbs.h fb_conv_header=@stem@.fb_conv.h
        CONVERTER     src/@stem@.fb_conv.cpp
    )

    # ── From the structs: .fbs files and conversions ──

    _lux_message_format_job(flatbuffers
        "fbs|${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.fbs.inja|fbs|.fbs"
        "converter_header|${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.fb_conv.h.inja|include|.fb_conv.h"
        "converter|${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.fb_conv.cpp.inja|src|.fb_conv.cpp"
    )

    # ── From the .fbs files: flatc's headers, and the fingerprints ──

    _lux_message_format_schemas(lux_target_add_flatbuffers_messages SCHEMA_ROOT fbs .fbs)

    set(flatc_arguments --cpp --scoped-enums --keep-prefix --filename-suffix .fbs)
    foreach(root IN LISTS schema_roots)
        list(APPEND flatc_arguments -I "${root}")
    endforeach()
    file(MAKE_DIRECTORY "${out}/include" "${out}/fbs" "${out}/src")

    set(flatc_headers "")
    foreach(schema IN LISTS schemas)
        string(REPLACE "|" ";" parts "${schema}")
        list(GET parts 0 root)
        list(GET parts 1 relative)
        set(header "${out}/include/${relative}.fbs.h")
        get_filename_component(header_dir "${header}" DIRECTORY)
        add_custom_command(
            OUTPUT  "${header}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${header_dir}"
            COMMAND flatbuffers::flatc ${flatc_arguments} -o "${header_dir}" "${root}/${relative}.fbs"
            # Any of the set's files may be included by this one.
            DEPENDS ${schema_list}
            COMMENT "Generating C++ from ${relative}.fbs"
            VERBATIM
        )
        list(APPEND flatc_headers "${header}")
    endforeach()

    list(JOIN schema_roots "|" roots_argument)
    list(JOIN schema_paths "|" schemas_argument)
    # A fingerprint covers the files a schema includes, wherever they are —
    # the built-in schemas of the installed library among them.  The script
    # names them all in a depfile, so that a change to any of them (a newer
    # lux-communication) fingerprints again; DEPENDS can only name this set's.
    # Where the generator cannot take a depfile, every schema below the
    # include directories stands in for it.
    set(fingerprint_depends ${schema_list} "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/fbs_fingerprints.cmake")
    set(fingerprint_depfile "")
    if(CMAKE_GENERATOR MATCHES "Ninja" OR CMAKE_VERSION VERSION_GREATER_EQUAL 3.21)
        set(fingerprint_depfile DEPFILE "${out}/src/fbs_fingerprints.d")
    else()
        foreach(root IN LISTS schema_roots)
            file(GLOB_RECURSE root_schemas CONFIGURE_DEPENDS "${root}/*.fbs")
            list(APPEND fingerprint_depends ${root_schemas})
        endforeach()
    endif()
    add_custom_command(
        OUTPUT  "${out}/src/fbs_fingerprints.h"
        COMMAND ${CMAKE_COMMAND} "-DOUTPUT=${out}/src/fbs_fingerprints.h" "-DROOTS=${roots_argument}"
                                 "-DSCHEMAS=${schemas_argument}" "-DDEPFILE=${out}/src/fbs_fingerprints.d"
                                 -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/fbs_fingerprints.cmake"
        DEPENDS ${fingerprint_depends}
        ${fingerprint_depfile}
        COMMENT "Fingerprinting the flatbuffers schemas of ${ARGS_TARGET}"
        VERBATIM
    )
    target_include_directories(${ARGS_TARGET} PRIVATE "${out}/src")

    # ── The function that hands the messages to the communication library ──

    _lux_message_format_register(
        FUNCTION      lux_target_add_flatbuffers_messages
        FORMAT        flatbuffers
        FORMAT_HEADER lux/communication/codec/flatbuffers.hpp
        REGISTER_CALL registerFlatbuffers
        PREAMBLE      [=[// Written when the project is built: a fingerprint of every schema file.
#include "fbs_fingerprints.h"

]=]
        COMPONENT     lux::communication::codec_flatbuffers
        SOURCES       ${converters} ${flatc_headers} "${out}/src/fbs_fingerprints.h"
    )
endfunction()
