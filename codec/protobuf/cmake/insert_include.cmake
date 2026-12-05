# cmake -DHEADER=<file.pb.h> -DINCLUDE=<header> -P insert_include.cmake
#
# Makes a header protoc generated include <INCLUDE> (where the macro its
# classes are exported with is defined), at the place protoc leaves for it.

# A script to run (cmake -P), not one to include: included, it does nothing.
if(NOT CMAKE_SCRIPT_MODE_FILE)
    return()
endif()

file(READ "${HEADER}" text)
string(REPLACE "// @@protoc_insertion_point(includes)"
               "// @@protoc_insertion_point(includes)\n#include <${INCLUDE}>" text "${text}")
file(WRITE "${HEADER}" "${text}")
