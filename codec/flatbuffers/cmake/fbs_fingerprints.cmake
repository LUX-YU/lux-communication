# cmake -DOUTPUT=<header> -DROOTS=<dir|dir|...> -DSCHEMAS=<path.fbs|path.fbs|...>
#       -P fbs_fingerprints.cmake
#
# Writes <header>: for each of the schema files (paths as they are included,
# found below one of the roots), a fingerprint of its text and of the files it
# includes.
#
# A flatbuffers table finds its fields by their position in the schema, so
# two builds can exchange a message only when their schemas of it are the
# same.  The fingerprint goes into the id of the encoding, and endpoints
# whose ids differ do not use it with each other.
#
# Taken from the text without its carriage returns: a checkout with other
# line endings has the same schemas.
#
# With -DDEPFILE=<file>, also writes there (make syntax) every schema file it
# read, those it reached through includes in other directories too: the build
# then fingerprints again when any of them changes — a schema of the installed
# library a project includes, say, not only the project's own.

# A script to run (cmake -P), not one to include: included, it does nothing.
if(NOT CMAKE_SCRIPT_MODE_FILE)
    return()
endif()

cmake_minimum_required(VERSION 3.19)

string(REPLACE "|" ";" roots "${ROOTS}")
string(REPLACE "|" ";" schemas "${SCHEMAS}")

function(fingerprint relative out)
    string(MAKE_C_IDENTIFIER "${relative}" key)
    get_property(known GLOBAL PROPERTY FINGERPRINT_${key})
    if(known)
        set(${out} ${known} PARENT_SCOPE)
        return()
    endif()
    set(file "")
    foreach(root IN LISTS roots)
        if(EXISTS "${root}/${relative}")
            set(file "${root}/${relative}")
            break()
        endif()
    endforeach()
    if(NOT file)
        message(FATAL_ERROR "fbs_fingerprints: ${relative} is below none of the schema directories")
    endif()
    set_property(GLOBAL APPEND PROPERTY FINGERPRINT_FILES "${file}")
    file(READ "${file}" text)
    string(REPLACE "\r" "" text "${text}")
    set(material "${text}")
    string(REGEX MATCHALL "include \"[^\"]+\"" includes "${text}")
    foreach(line IN LISTS includes)
        string(REGEX REPLACE "include \"([^\"]+)\"" "\\1" included "${line}")
        fingerprint("${included}" included_fingerprint)
        string(APPEND material "\n${included_fingerprint}")
    endforeach()
    string(SHA256 digest "${material}")
    string(SUBSTRING "${digest}" 0 14 value) # 56 bits: what an encoding id holds
    set_property(GLOBAL PROPERTY FINGERPRINT_${key} ${value})
    set(${out} ${value} PARENT_SCOPE)
endfunction()

set(constants "")
foreach(schema IN LISTS schemas)
    fingerprint("${schema}" value)
    string(REGEX REPLACE "\\.fbs$" "" name "${schema}")
    string(MAKE_C_IDENTIFIER "${name}" name)
    string(APPEND constants "    inline constexpr std::uint64_t ${name} = 0x${value}ull;\n")
endforeach()

set(content "// Written when the project was built (lux_target_add_flatbuffers_messages).
// What tells apart builds whose flatbuffers schemas differ: per schema file,
// a hash of its text and of the files it includes.
#pragma once
#include <cstdint>

namespace lux::communication::codec::fbs_fingerprint
{
${constants}}
")
if(DEPFILE)
    get_property(read GLOBAL PROPERTY FINGERPRINT_FILES)
    list(REMOVE_DUPLICATES read)
    string(REPLACE " " "\\ " rule "${OUTPUT}")
    string(APPEND rule ":")
    foreach(path IN LISTS read)
        file(REAL_PATH "${path}" path)
        string(REPLACE " " "\\ " path "${path}")
        string(APPEND rule " ${path}")
    endforeach()
    file(WRITE "${DEPFILE}" "${rule}\n")
endif()

if(EXISTS "${OUTPUT}")
    file(READ "${OUTPUT}" existing)
    if(existing STREQUAL content)
        return()
    endif()
endif()
file(WRITE "${OUTPUT}" "${content}")
