# What is derived from message structs is generated when the project is built,
# with lux-cxx's reflection generator, into the build directory.
#
# A message struct says what it is with the marks of msg_meta.hpp:
#
#     // <include root>/my/msgs/reading.st.h
#     namespace my::msgs
#     {
#         struct LUX_MSG_STRUCT(Reading) ReadingS
#         {
#             LUX_MSG_FIELD(1) lux::communication::builtin_msgs::common_msgs::TimestampS timestamp;
#             LUX_MSG_FIELD(2) double value;
#         };
#     }
#     #ifndef __LUX_PARSE_TIME__
#     #include "my/msgs/reading.meta.h"
#     #endif
#
# The directory of a header below the include root is the namespace of its
# structs, and the package of its messages: my/msgs -> my::msgs -> my.msgs.
#
# This file (component lux::communication::message) has the one function
# every message header needs:
#
#     lux_target_add_message_meta(
#         TARGET        <target>        # the library the headers belong to (may be header-only)
#         INCLUDE_ROOT  <dir>           # what the headers are included relative to
#         HEADERS       <header> ...    # those with LUX_MSG_STRUCT in them
#         [OUTPUT_DIR   <dir>]          # default: <binary dir>/lux_messages/<target>/meta
#     )
#
# which generates <name>.meta.h for each header — the message's name and its
# fields, for the libraries that carry it — below <OUTPUT_DIR>/include, and
# adds that directory to the target's interface.  Install it with the headers.
#
# The wire formats have functions of the same shape, in their own components
# (see codec/); what they share is below.
#
# Needs lux-cxx's reflection generator when the project is built (lux-cxx
# built with ENABLE_REFLECTION=ON); what is built needs nothing of lux-cxx.

include_guard(GLOBAL)

# ── lux-cxx's code generation functions ──────────────────────────────────────

# The generator runs on the machine that builds, whatever the build is for.
# Cross-compiling, the lux-cxx found for the target has none (it is not built
# with reflection for the target): then say where the build machine's is —
#
#     -DLUX_CXX_CODEGEN_DIR=<build machine's lux-cxx>/share/lux-cxx/reflection_generator/cmake_scripts
#     -DLUX_META_GENERATOR_EXECUTABLE=<build machine's lux-cxx>/bin/lux_meta_generator[.exe]
set(LUX_CXX_CODEGEN_DIR "" CACHE PATH
    "Where lux-cxx's meta.cmake is, when it is not that of the lux-cxx found (cross-compiling)")

macro(_lux_message_require_generator)
    if(NOT COMMAND lux_add_codegen_job AND LUX_CXX_CODEGEN_DIR)
        include("${LUX_CXX_CODEGEN_DIR}/meta.cmake")
    endif()
    if(NOT COMMAND lux_add_codegen_job)
        find_package(lux-cxx QUIET COMPONENTS reflection_generator)
        if(TARGET lux::cxx::reflection_generator)
            include_component_cmake_scripts(lux::cxx::reflection_generator)
        endif()
    endif()
    if(NOT COMMAND lux_add_codegen_job OR NOT TARGET lux::cxx::lux_meta_generator)
        message(FATAL_ERROR
            "Generating from message structs needs lux-cxx's reflection generator "
            "(lux_meta_generator and the component lux::cxx::reflection_generator), "
            "which lux-cxx has when it is built with -DENABLE_REFLECTION=ON.  "
            "Cross-compiling, point LUX_CXX_CODEGEN_DIR and LUX_META_GENERATOR_EXECUTABLE "
            "at the build machine's (see lux_message_codegen.cmake).")
    endif()
endmacro()

# ── The headers of a set, and what their marks say ───────────────────────────
#
# _lux_message_scan(<prefix> INCLUDE_ROOT <dir> HEADERS <header> ...)
#
# Sets in the caller's scope:
#   <prefix>_HEADERS    the headers, absolute
#   <prefix>_LOGICAL    for each, what the generator calls it: <stem>.h
#   <prefix>_SET        a JSON document:
#       { "files":   { "<logical>": { "header", "stem", "package", "namespace" } },
#         "structs": [ { "type", "name", "message", "package", "stem" } ],
#         "enums":   [ { "type", "name", "in", "package", "stem" } ] }
#     header     my/msgs/reading.st.h
#     stem       my/msgs/reading          (what generated files are named after)
#     package    my.msgs                  namespace  my::msgs
#     type       my::msgs::ReadingS       name  Reading       message  my.msgs.Reading
#     in         (enums) the message the enum is nested in, or ""
#
# The names are read from the marks in the text; everything else about the
# structs is the generator's business, when the project is built.
function(_lux_message_scan prefix)
    cmake_parse_arguments(ARGS "" "INCLUDE_ROOT" "HEADERS" ${ARGN})
    if(NOT ARGS_INCLUDE_ROOT OR NOT ARGS_HEADERS)
        message(FATAL_ERROR "message headers: INCLUDE_ROOT and HEADERS are required")
    endif()
    get_filename_component(root "${ARGS_INCLUDE_ROOT}" ABSOLUTE)

    set(headers "")
    set(logical_paths "")
    set(files "{}")
    set(structs "[]")
    set(enums "[]")
    set(struct_count 0)
    set(enum_count 0)

    foreach(header IN LISTS ARGS_HEADERS)
        get_filename_component(header "${header}" ABSOLUTE)
        if(NOT EXISTS "${header}")
            message(FATAL_ERROR "message headers: ${header} does not exist")
        endif()
        file(RELATIVE_PATH relative "${root}" "${header}")
        if(relative MATCHES "^\\.\\.")
            message(FATAL_ERROR "message headers: ${header} is not below the include root ${root}")
        endif()
        get_filename_component(directory "${relative}" DIRECTORY)
        get_filename_component(name "${relative}" NAME_WE)
        if(directory STREQUAL "")
            message(FATAL_ERROR "message headers: ${header} lies in the include root itself; "
                                "its directory below the root is the namespace of its structs")
        endif()
        set(stem "${directory}/${name}")
        # The generator names its output after this path, less its extension:
        # one extension, whatever the header has (reading.st.h).
        set(logical "${stem}.h")
        string(REPLACE "/" "." package "${directory}")
        string(REPLACE "/" "::" namespace "${directory}")

        file(READ "${header}" text)
        if(NOT text MATCHES "LUX_MSG_STRUCT\\(")
            message(FATAL_ERROR "message headers: ${relative} has no LUX_MSG_STRUCT in it")
        endif()

        # Fields are declared in the order of their numbers: that order is
        # the order they are visited in, and written in by formats that go
        # by position.
        string(REGEX MATCHALL "LUX_MSG_(STRUCT|FIELD)\\(([A-Za-z0-9_]+)" marks "${text}")
        set(previous -1)
        foreach(mark IN LISTS marks)
            string(REGEX MATCH "LUX_MSG_(STRUCT|FIELD)\\(([A-Za-z0-9_]+)" _ "${mark}")
            if(CMAKE_MATCH_1 STREQUAL "STRUCT")
                set(previous -1)
            elseif(NOT CMAKE_MATCH_2 GREATER previous)
                message(FATAL_ERROR "message headers: ${relative}: field number ${CMAKE_MATCH_2} follows "
                                    "${previous}; declare the fields in the order of their numbers")
            else()
                set(previous ${CMAKE_MATCH_2})
            endif()
        endforeach()

        set(entry "{}")
        string(JSON entry SET "${entry}" header    "\"${relative}\"")
        string(JSON entry SET "${entry}" stem      "\"${stem}\"")
        string(JSON entry SET "${entry}" package   "\"${package}\"")
        string(JSON entry SET "${entry}" namespace "\"${namespace}\"")
        string(JSON files SET "${files}" "${logical}" "${entry}")

        set(struct_mark "LUX_MSG_STRUCT\\(([A-Za-z0-9_]+)\\)[ \t\r\n]+([A-Za-z0-9_]+)")
        string(REGEX MATCHALL "${struct_mark}" marks "${text}")
        foreach(mark IN LISTS marks)
            string(REGEX MATCH "${struct_mark}" _ "${mark}")
            set(entry "{}")
            string(JSON entry SET "${entry}" type    "\"${namespace}::${CMAKE_MATCH_2}\"")
            string(JSON entry SET "${entry}" name    "\"${CMAKE_MATCH_1}\"")
            string(JSON entry SET "${entry}" message "\"${package}.${CMAKE_MATCH_1}\"")
            string(JSON entry SET "${entry}" package "\"${package}\"")
            string(JSON entry SET "${entry}" stem    "\"${stem}\"")
            string(JSON structs SET "${structs}" ${struct_count} "${entry}")
            math(EXPR struct_count "${struct_count} + 1")
        endforeach()

        # LUX_MSG_ENUM(Name) or LUX_MSG_ENUM(Name, Message): nested in that message.
        set(enum_mark "LUX_MSG_ENUM\\(([A-Za-z0-9_]+)(,[ \t]*([A-Za-z0-9_]+))?\\)[ \t\r\n]+([A-Za-z0-9_]+)")
        string(REGEX MATCHALL "${enum_mark}" marks "${text}")
        foreach(mark IN LISTS marks)
            string(REGEX MATCH "${enum_mark}" _ "${mark}")
            set(entry "{}")
            string(JSON entry SET "${entry}" type    "\"${namespace}::${CMAKE_MATCH_4}\"")
            string(JSON entry SET "${entry}" name    "\"${CMAKE_MATCH_1}\"")
            string(JSON entry SET "${entry}" in      "\"${CMAKE_MATCH_3}\"")
            string(JSON entry SET "${entry}" package "\"${package}\"")
            string(JSON entry SET "${entry}" stem    "\"${stem}\"")
            string(JSON enums SET "${enums}" ${enum_count} "${entry}")
            math(EXPR enum_count "${enum_count} + 1")
        endforeach()

        list(APPEND headers "${header}")
        list(APPEND logical_paths "${logical}")
    endforeach()

    # The names come from the text of the headers: when it changes, look again.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${headers})

    set(set "{}")
    string(JSON set SET "${set}" files   "${files}")
    string(JSON set SET "${set}" structs "${structs}")
    string(JSON set SET "${set}" enums   "${enums}")

    set(${prefix}_HEADERS "${headers}"       PARENT_SCOPE)
    set(${prefix}_LOGICAL "${logical_paths}" PARENT_SCOPE)
    set(${prefix}_SET     "${set}"           PARENT_SCOPE)
endfunction()

# ── A job of lux-cxx's generator over the headers of a set ───────────────────
#
# _lux_message_codegen_job(<job> TARGET <target> HEADERS <absolute> ... LOGICAL <relative> ...)
#
# The generator parses the headers the way a compiler would compile them for
# <target>: with the target's include directories.  It reads those from a
# compile command, which is written here for the purpose — the project's own
# (compile_commands.json) is not needed, nor is it told about the compiler's
# other options, which are none of the parser's business.
function(_lux_message_codegen_job job)
    cmake_parse_arguments(ARGS "" "TARGET" "HEADERS;LOGICAL" ${ARGN})

    # What a source of the target is compiled with: for a header-only library
    # (which has no sources of its own), what it tells those that use it.
    get_target_property(type ${ARGS_TARGET} TYPE)
    if(type STREQUAL "INTERFACE_LIBRARY")
        set(include_directories "$<TARGET_PROPERTY:${ARGS_TARGET},INTERFACE_INCLUDE_DIRECTORIES>")
    else()
        set(include_directories "$<TARGET_PROPERTY:${ARGS_TARGET},INCLUDE_DIRECTORIES>")
    endif()

    set(work "${CMAKE_CURRENT_BINARY_DIR}/lux_codegen")
    set(unit "${work}/${job}.unit.cpp")
    set(commands "${work}/${job}.compile_commands.json")
    file(GENERATE OUTPUT "${unit}" CONTENT
"// Stands for the sources of ${ARGS_TARGET}: its compile command tells the
// reflection generator where the headers of the messages are.
")
    # ("output": the generator picks the command of the target it is run for
    # by the object directory CMake would have used.)
    file(GENERATE OUTPUT "${commands}" CONTENT
"[ { \"directory\": \"${work}\", \"file\": \"${unit}\",
    \"output\": \"CMakeFiles/${ARGS_TARGET}.dir/${job}.unit.o\",
    \"arguments\": [ \"clang++\", \"-std=c++20\", \"-I$<JOIN:${include_directories},\", \"-I>\", \"-c\", \"${unit}\" ] } ]
")

    # A header that ends in .h is C to a compiler that is not told otherwise;
    # and one that is parsed by itself is no place for "#pragma once", it finds.
    set(options -x c++ -Wno-pragma-once-outside-header)
    # Cross-compiling, the headers are parsed as the target sees them: its
    # system headers, its sizes of `long` and the like.  (The generator itself
    # runs here, and would otherwise take this machine for the target.)  The
    # builtin headers (stddef.h) are then those of the compiler that builds
    # for the target, when that is a clang: they go with its system headers.
    set(resource_dir "")
    if(CMAKE_CROSSCOMPILING)
        if(CMAKE_CXX_COMPILER_TARGET)
            list(APPEND options "--target=${CMAKE_CXX_COMPILER_TARGET}")
        endif()
        if(CMAKE_SYSROOT)
            list(APPEND options "--sysroot=${CMAKE_SYSROOT}")
        endif()
        if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
            execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-resource-dir
                            OUTPUT_VARIABLE resource_dir OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        endif()
    endif()
    # libclang does not find its own builtin headers by itself everywhere;
    # where a clang is installed, it says where they are.  That is a matter of
    # the machine the generator runs on.
    if(NOT resource_dir AND NOT CMAKE_HOST_WIN32)
        find_program(LUX_MESSAGE_CLANG NAMES clang clang++
                     DOC "A clang, asked where libclang's builtin headers are")
        if(LUX_MESSAGE_CLANG)
            execute_process(COMMAND "${LUX_MESSAGE_CLANG}" -print-resource-dir
                            OUTPUT_VARIABLE resource_dir OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        endif()
    endif()
    if(resource_dir)
        list(APPEND options -resource-dir "${resource_dir}")
    endif()

    lux_add_codegen_job(
        NAME                  ${job}
        MARKER                msg
        TARGET_FILES          ${ARGS_HEADERS}
        LOGICAL_PATHS         ${ARGS_LOGICAL}
        COMPILE_COMMANDS      "${commands}"
        SOURCE_FILE           "${unit}"
        EXTRA_COMPILE_OPTIONS ${options}
    )
endfunction()

# ── The description of the structs (<name>.meta.h) ───────────────────────────

function(lux_target_add_message_meta)
    cmake_parse_arguments(ARGS "" "TARGET;INCLUDE_ROOT;OUTPUT_DIR" "HEADERS" ${ARGN})
    if(NOT ARGS_TARGET OR NOT TARGET "${ARGS_TARGET}")
        message(FATAL_ERROR "lux_target_add_message_meta: TARGET must be a target")
    endif()
    if(ARGS_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "lux_target_add_message_meta: unknown arguments: ${ARGS_UNPARSED_ARGUMENTS}")
    endif()
    _lux_message_require_generator()
    _lux_message_scan(messages INCLUDE_ROOT "${ARGS_INCLUDE_ROOT}" HEADERS ${ARGS_HEADERS})

    # The header must include what is generated from it, or its structs would
    # be nameless to the libraries that carry them in some translation units.
    string(JSON files GET "${messages_SET}" files)
    foreach(header logical IN ZIP_LISTS messages_HEADERS messages_LOGICAL)
        string(JSON stem GET "${files}" "${logical}" stem)
        string(JSON relative GET "${files}" "${logical}" header)
        file(READ "${header}" text)
        if(NOT text MATCHES "#include \"${stem}\\.meta\\.h\"")
            message(FATAL_ERROR "lux_target_add_message_meta: ${relative} must end with\n"
                                "  #ifndef __LUX_PARSE_TIME__\n"
                                "  #include \"${stem}.meta.h\"\n"
                                "  #endif")
        endif()
    endforeach()

    if(NOT ARGS_OUTPUT_DIR)
        set(ARGS_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/lux_messages/${ARGS_TARGET}/meta")
    endif()
    set(description "${ARGS_OUTPUT_DIR}/messages.json")
    file(GENERATE OUTPUT "${description}" CONTENT "${messages_SET}\n")

    set(job "${ARGS_TARGET}_message_meta")
    _lux_message_codegen_job(${job}
        TARGET  ${ARGS_TARGET}
        HEADERS ${messages_HEADERS}
        LOGICAL ${messages_LOGICAL}
    )
    lux_codegen_add_projection(
        JOB           ${job}
        NAME          meta
        TEMPLATE      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.meta.h.inja"
        OUTPUT_ROOT   "${ARGS_OUTPUT_DIR}/include"
        OUTPUT_SUFFIX .meta.h
        JSON_FILE     "custom=${description}"
    )
    # Headers: nothing to compile, and found through the target's interface.
    lux_target_add_codegen(TARGET ${ARGS_TARGET} JOB ${job} DONT_ADD_TO_SOURCE DONT_INCLUDE)
    get_target_property(type ${ARGS_TARGET} TYPE)
    if(type STREQUAL "INTERFACE_LIBRARY")
        target_include_directories(${ARGS_TARGET} INTERFACE "$<BUILD_INTERFACE:${ARGS_OUTPUT_DIR}/include>")
    else()
        target_include_directories(${ARGS_TARGET} PUBLIC "$<BUILD_INTERFACE:${ARGS_OUTPUT_DIR}/include>")
    endif()
endfunction()

# ── What the wire formats share ──────────────────────────────────────────────
# (their own lux_target_add_<format>_messages functions)

# Where this file's templates and tables are.
function(_lux_message_codegen_dir out)
    set(${out} "${CMAKE_CURRENT_FUNCTION_LIST_DIR}" PARENT_SCOPE)
endfunction()

# _lux_message_merge(<out> SECTIONS <name> ... FILES <json> ...)
#
# <out>: a JSON object with those members, each the union of the members of
# that name in the files (objects; a later file's entry replaces an earlier).
# Type tables are merged with this: a format's own, a project's, another set's.
function(_lux_message_merge out)
    cmake_parse_arguments(ARGS "" "" "SECTIONS;FILES" ${ARGN})
    set(result "{}")
    foreach(section IN LISTS ARGS_SECTIONS)
        string(JSON result SET "${result}" ${section} "{}")
    endforeach()
    foreach(table IN LISTS ARGS_FILES)
        if(NOT EXISTS "${table}")
            message(FATAL_ERROR "message type table ${table} does not exist")
        endif()
        file(READ "${table}" text)
        foreach(section IN LISTS ARGS_SECTIONS)
            string(JSON count ERROR_VARIABLE absent LENGTH "${text}" ${section})
            if(absent OR count EQUAL 0)
                continue()
            endif()
            math(EXPR last "${count} - 1")
            foreach(i RANGE ${last})
                string(JSON key MEMBER "${text}" ${section} ${i})
                string(JSON value GET "${text}" ${section} "${key}")
                string(JSON type TYPE "${text}" ${section} "${key}")
                if(type STREQUAL "STRING")
                    set(value "\"${value}\"")
                endif()
                string(JSON result SET "${result}" ${section} "${key}" "${value}")
            endforeach()
        endforeach()
    endforeach()
    set(${out} "${result}" PARENT_SCOPE)
endfunction()

# Writes <content> to <path> now, and only when that changes the file: what
# is generated from it is then not generated again for nothing.
function(_lux_message_write path content)
    if(EXISTS "${path}")
        file(READ "${path}" existing)
        if(existing STREQUAL content)
            return()
        endif()
    endif()
    file(WRITE "${path}" "${content}")
endfunction()

# ── The steps of lux_target_add_<format>_messages ────────────────────────────
#
# Each wire format's function (codec/<format>/cmake) is these steps, with what
# is the format's own in between: its compiler, and what it makes of the
# schema files.
#
#   _lux_message_format_begin      the arguments; the headers and their marks
#   _lux_message_format_types      which C++ type is which type of the format;
#                                  what the templates and the registration
#                                  function are told
#   _lux_message_format_job        the schema files and the conversions, from
#                                  the structs (lux-cxx's generator)
#   _lux_message_format_schemas    the schema files to compile: generated, and
#                                  those written by hand
#   _lux_message_format_register   the registration function; all of it into
#                                  the target
#
# They pass what they find on in the calling function's variables.

# _lux_message_format_begin(<function> <format> <root keyword> <files keyword> <arguments>...)
#
# <function> is the caller (for messages), <format> its format (protobuf,
# flatbuffers), and the two keywords are its names for the hand-written schema
# files and the directory they are named relative to (SCHEMA_ROOT / SCHEMAS).
#
# Sets, in the calling function: ARGS_<keyword> for all of its arguments, out
# (where it generates), register_namespace and register_function (REGISTER),
# schema_root (absolute, or empty), schema_files, and those of _lux_message_scan
# (messages_HEADERS, messages_LOGICAL, messages_SET).
macro(_lux_message_format_begin _caller _format _root_keyword _files_keyword)
    cmake_parse_arguments(ARGS "BUILTIN;BIND_ONLY"
        "TARGET;INCLUDE_ROOT;REGISTER;REGISTER_HEADER;${_root_keyword};EXPORT_MACRO;EXPORT_HEADER;OUTPUT_DIR"
        "HEADERS;${_files_keyword};TYPES" ${ARGN})
    if(ARGS_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "${_caller}: unknown arguments: ${ARGS_UNPARSED_ARGUMENTS}")
    endif()

    if(NOT ARGS_TARGET OR NOT TARGET "${ARGS_TARGET}")
        message(FATAL_ERROR "${_caller}: TARGET must be a target")
    endif()
    if(NOT ARGS_REGISTER MATCHES "^(.+)::([A-Za-z_][A-Za-z0-9_]*)$")
        message(FATAL_ERROR "${_caller}: REGISTER must name a function in a namespace (ns::function)")
    endif()
    set(register_namespace "${CMAKE_MATCH_1}")
    set(register_function  "${CMAKE_MATCH_2}")
    set(schema_files ${ARGS_${_files_keyword}})
    set(schema_root "")
    if(ARGS_${_root_keyword})
        get_filename_component(schema_root "${ARGS_${_root_keyword}}" ABSOLUTE)
    endif()
    if(schema_files AND NOT schema_root)
        message(FATAL_ERROR "${_caller}: ${_files_keyword} needs ${_root_keyword}, the directory they are named relative to")
    endif()
    if(ARGS_EXPORT_MACRO AND NOT ARGS_EXPORT_HEADER)
        message(FATAL_ERROR "${_caller}: EXPORT_MACRO needs EXPORT_HEADER, the header that defines it")
    endif()
    if(NOT ARGS_OUTPUT_DIR)
        set(ARGS_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/lux_messages/${ARGS_TARGET}/${_format}")
    endif()
    set(out "${ARGS_OUTPUT_DIR}")

    _lux_message_require_generator()
    _lux_message_scan(messages INCLUDE_ROOT "${ARGS_INCLUDE_ROOT}" HEADERS ${ARGS_HEADERS})
endmacro()

# _lux_message_format_types(
#     FORMAT          <format>
#     SCHEMA_DIR      <dir>             # below <out>: where the schema files are generated (proto, fbs)
#     BUILTIN_TABLE   <file.json>       # installed: the built-in messages' type table (next to the format's script)
#     BUILTIN_ASSET   <component> <asset>   # installed: the directories of their schema files
#     SECTIONS        <name> ...        # of the type tables (types, and names for protobuf)
#     STRUCT          <pattern>         # a struct's entry in the type table
#     ENUM            <pattern>         # an enum's entry
#     INCLUDE         <pattern>         # what the registration function includes, once per header
#     BINDING         <pattern>         # its statement that gives a struct its codec (without the ";")
#     FILE_FIELDS     <name>=<pattern> ...  # what the templates are told of each header, besides
#     CONVERTER       <pattern>         # the source of a header's conversions (relative to <out>)
# )
#
# The patterns are configured (@name@) with: type, name, message, package,
# stem, header (of the structs: my::msgs::ReadingS, Reading, my.msgs.Reading,
# my.msgs, my/msgs/reading, my/msgs/reading.st.h), class (the message as a C++
# name: my::msgs::Reading), schema (the stem as an identifier), and for an
# enum dotted (Nested.Name, or Name) and joined (NestedName, or Name).
#
# Writes <out>/<format>_types.json (this set's table, with those it was
# given: for the sets whose structs have fields of this one's) and
# <out>/messages.json (what the templates are told).  Sets, in the calling
# function: table (the merged type table), schema_roots (where the schema
# files are looked for: the generated ones, schema_root, the built-in ones),
# includes and bindings (text for the registration function), schema_stems
# (one per header) and converters (their sources).
function(_lux_message_format_types)
    cmake_parse_arguments(PARSE_ARGV 0 F ""
        "FORMAT;SCHEMA_DIR;BUILTIN_TABLE;STRUCT;ENUM;INCLUDE;BINDING;CONVERTER"
        "BUILTIN_ASSET;SECTIONS;FILE_FIELDS")

    # The tables: the built-in messages' (unless these are they), those given.
    set(tables ${ARGS_TYPES})
    set(roots "${out}/${F_SCHEMA_DIR}")
    if(schema_root)
        list(APPEND roots "${schema_root}")
    endif()
    if(NOT ARGS_BUILTIN)
        # In this project's own build the component says where they are;
        # installed, they lie next to the format's script and in its assets.
        string(TOUPPER "${F_FORMAT}" upper)
        get_property(builtin_types GLOBAL PROPERTY LUX_CODEC_${upper}_TYPES)
        get_property(builtin_roots GLOBAL PROPERTY LUX_CODEC_${upper}_SCHEMA_ROOTS)
        if(NOT builtin_types)
            set(builtin_types "${F_BUILTIN_TABLE}")
            list(GET F_BUILTIN_ASSET 0 component)
            list(GET F_BUILTIN_ASSET 1 asset)
            component_get_assets(${component} ${asset} builtin_roots)
        endif()
        list(PREPEND tables "${builtin_types}")
        list(APPEND roots ${builtin_roots})
    endif()
    _lux_message_merge(table SECTIONS ${F_SECTIONS} FILES ${tables})

    # This set's structs and enums: an entry each, and for the structs what
    # the registration function does with them.
    string(JSON types GET "${table}" types)
    string(JSON structs GET "${messages_SET}" structs)
    string(JSON enums GET "${messages_SET}" enums)
    string(JSON files GET "${messages_SET}" files)
    set(includes "")
    set(bindings "")
    set(seen_stems "")
    string(JSON count LENGTH "${structs}")
    math(EXPR last "${count} - 1")
    foreach(i RANGE ${last})
        string(JSON type    GET "${structs}" ${i} type)
        string(JSON name    GET "${structs}" ${i} name)
        string(JSON message GET "${structs}" ${i} message)
        string(JSON package GET "${structs}" ${i} package)
        string(JSON stem    GET "${structs}" ${i} stem)
        string(JSON header  GET "${files}" "${stem}.h" header)
        string(REPLACE "." "::" class "${message}")
        string(MAKE_C_IDENTIFIER "${stem}" schema)

        string(CONFIGURE "${F_STRUCT}" entry @ONLY)
        string(JSON types SET "${types}" "${type}" "${entry}")
        if(NOT stem IN_LIST seen_stems)
            list(APPEND seen_stems "${stem}")
            string(CONFIGURE "${F_INCLUDE}" text @ONLY)
            string(APPEND includes "${text}")
        endif()
        string(CONFIGURE "${F_BINDING}" text @ONLY)
        string(APPEND bindings "${text};\n")
    endforeach()
    string(JSON count LENGTH "${enums}")
    if(count GREATER 0)
        math(EXPR last "${count} - 1")
        foreach(i RANGE ${last})
            string(JSON type    GET "${enums}" ${i} type)
            string(JSON name    GET "${enums}" ${i} name)
            string(JSON in      GET "${enums}" ${i} in)
            string(JSON package GET "${enums}" ${i} package)
            string(JSON stem    GET "${enums}" ${i} stem)
            set(dotted "${name}")
            set(joined "${in}${name}")
            if(in)
                set(dotted "${in}.${name}")
            endif()
            string(CONFIGURE "${F_ENUM}" entry @ONLY)
            string(JSON types SET "${types}" "${type}" "${entry}")
        endforeach()
    endif()
    string(JSON table SET "${table}" types "${types}")
    _lux_message_write("${out}/${F_FORMAT}_types.json" "${table}\n")

    # What the templates are told of each header.
    set(schema_stems "")
    set(sources "")
    string(JSON count LENGTH "${files}")
    math(EXPR last "${count} - 1")
    foreach(i RANGE ${last})
        string(JSON logical MEMBER "${files}" ${i})
        string(JSON stem    GET "${files}" "${logical}" stem)
        string(JSON package GET "${files}" "${logical}" package)
        foreach(field IN LISTS F_FILE_FIELDS)
            string(FIND "${field}" "=" at)
            string(SUBSTRING "${field}" 0 ${at} key)
            math(EXPR at "${at} + 1")
            string(SUBSTRING "${field}" ${at} -1 pattern)
            string(CONFIGURE "${pattern}" value @ONLY)
            string(JSON files SET "${files}" "${logical}" ${key} "\"${value}\"")
        endforeach()
        list(APPEND schema_stems "${stem}")
        string(CONFIGURE "${F_CONVERTER}" source @ONLY)
        list(APPEND sources "${out}/${source}")
    endforeach()

    _lux_message_codegen_dir(shared_dir)
    file(READ "${shared_dir}/scalar_types.json" custom)
    string(JSON custom SET "${custom}" files "${files}")
    foreach(section IN LISTS F_SECTIONS)
        string(JSON value GET "${table}" ${section})
        string(JSON custom SET "${custom}" ${section} "${value}")
    endforeach()
    string(JSON custom SET "${custom}" export_macro  "\"${ARGS_EXPORT_MACRO}\"")
    string(JSON custom SET "${custom}" export_header "\"${ARGS_EXPORT_HEADER}\"")
    _lux_message_write("${out}/messages.json" "${custom}\n")

    set(table        "${table}"        PARENT_SCOPE)
    set(schema_roots "${roots}"        PARENT_SCOPE)
    set(includes     "${includes}"     PARENT_SCOPE)
    set(bindings     "${bindings}"     PARENT_SCOPE)
    set(schema_stems "${schema_stems}" PARENT_SCOPE)
    set(converters   "${sources}"      PARENT_SCOPE)
endfunction()

# _lux_message_format_job(<format> <projection> ...)
#
# lux-cxx's generator over the headers, for <ARGS_TARGET>: the fields checked
# (the shared validation), then each projection, given as
# <name>|<template>|<directory below out>|<suffix>.
function(_lux_message_format_job format)
    set(job "${ARGS_TARGET}_${format}_messages")
    _lux_message_codegen_job(${job}
        TARGET  ${ARGS_TARGET}
        HEADERS ${messages_HEADERS}
        LOGICAL ${messages_LOGICAL}
    )
    lux_codegen_add_validation(
        JOB       ${job}
        NAME      fields
        TEMPLATE  "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/message.validation.json.inja"
        JSON_FILE "custom=${out}/messages.json"
    )
    foreach(projection IN LISTS ARGN)
        string(REPLACE "|" ";" parts "${projection}")
        list(GET parts 0 name)
        list(GET parts 1 template)
        list(GET parts 2 directory)
        list(GET parts 3 suffix)
        lux_codegen_add_projection(
            JOB           ${job}
            NAME          ${name}
            TEMPLATE      "${template}"
            OUTPUT_ROOT   "${out}/${directory}"
            OUTPUT_SUFFIX ${suffix}
            JSON_FILE     "custom=${out}/messages.json"
        )
    endforeach()
    lux_target_add_codegen(TARGET ${ARGS_TARGET} JOB ${job} DONT_ADD_TO_SOURCE DONT_INCLUDE)
endfunction()

# _lux_message_format_schemas(<function> <root keyword> <schema dir> <extension>)
#
# The schema files to compile: those generated (<out>/<schema dir>), then
# those written by hand (schema_files, below schema_root).  Sets, in the
# calling function: schemas (each as <root>|<path below it, no extension>),
# schema_list (the files, absolute) and schema_paths (each path below its
# root, with the extension).
function(_lux_message_format_schemas caller root_keyword dir extension)
    set(pairs "")
    set(files_ "")
    set(paths "")
    foreach(stem IN LISTS schema_stems)
        list(APPEND pairs "${out}/${dir}|${stem}")
        list(APPEND files_ "${out}/${dir}/${stem}${extension}")
        list(APPEND paths "${stem}${extension}")
    endforeach()
    string(REPLACE "." "\\." pattern "${extension}")
    foreach(schema IN LISTS schema_files)
        get_filename_component(schema "${schema}" ABSOLUTE)
        file(RELATIVE_PATH relative "${schema_root}" "${schema}")
        if(relative MATCHES "^\\.\\." OR NOT relative MATCHES "${pattern}$")
            message(FATAL_ERROR "${caller}: ${schema} is not a ${extension} file below ${root_keyword}")
        endif()
        list(APPEND paths "${relative}")
        string(REGEX REPLACE "${pattern}$" "" relative "${relative}")
        list(APPEND pairs "${schema_root}|${relative}")
        list(APPEND files_ "${schema}")
    endforeach()
    set(schemas      "${pairs}" PARENT_SCOPE)
    set(schema_list  "${files_}" PARENT_SCOPE)
    set(schema_paths "${paths}" PARENT_SCOPE)
endfunction()

# _lux_message_format_register(
#     FUNCTION      <function>     # the caller, named in what it writes
#     FORMAT        <format>       # protobuf: "their protobuf codecs"
#     FORMAT_HEADER <header>       # what declares the format's bind/register functions
#     REGISTER_CALL <function>     # the format's registerProtobuf() / registerFlatbuffers()
#     [PREAMBLE     <text>]        # what the source includes besides, before the messages
#     COMPONENT     <component>    # what the target links (unless BUILTIN)
#     SOURCES       <file> ...     # the rest of what is generated, into the target
# )
#
# Writes the registration function (REGISTER, declared in REGISTER_HEADER
# when given) and puts all of it into the target.
function(_lux_message_format_register)
    cmake_parse_arguments(PARSE_ARGV 0 F "" "FUNCTION;FORMAT;FORMAT_HEADER;REGISTER_CALL;PREAMBLE;COMPONENT" "SOURCES")

    set(export_include "")
    set(export_prefix "")
    if(ARGS_EXPORT_MACRO)
        set(export_include "#include <${ARGS_EXPORT_HEADER}>\n")
        set(export_prefix "${ARGS_EXPORT_MACRO} ")
    endif()
    if(ARGS_BUILTIN OR ARGS_BIND_ONLY)
        set(register_format "")
        set(purpose "Gives the messages of ${ARGS_TARGET} their ${F_FORMAT} codecs.")
    else()
        set(register_format "        ::lux::communication::codec::${F_REGISTER_CALL}();\n")
        set(purpose "Registers ${F_FORMAT} with the process, and gives the messages of ${ARGS_TARGET}\n    /// their ${F_FORMAT} codecs.  Call it once, before the endpoints are created.")
    endif()
    if(ARGS_REGISTER_HEADER)
        _lux_message_write("${out}/include/${ARGS_REGISTER_HEADER}"
"// Written when the build was configured (${F_FUNCTION}).
#pragma once
${export_include}
namespace ${register_namespace}
{
    /// ${purpose}
    ${export_prefix}void ${register_function}();
}
")
    endif()
    _lux_message_write("${out}/src/register.cpp"
"// Written when the build was configured (${F_FUNCTION}).
#include <${F_FORMAT_HEADER}>
${export_include}
${F_PREAMBLE}${includes}
namespace ${register_namespace}
{
    ${export_prefix}void ${register_function}();

    /// ${purpose}
    void ${register_function}()
    {
${register_format}${bindings}    }
}
")

    target_sources(${ARGS_TARGET} PRIVATE ${F_SOURCES} "${out}/src/register.cpp")
    target_include_directories(${ARGS_TARGET} PUBLIC "$<BUILD_INTERFACE:${out}/include>")
    if(NOT ARGS_BUILTIN)
        target_link_libraries(${ARGS_TARGET} PUBLIC ${F_COMPONENT})
    endif()
endfunction()
