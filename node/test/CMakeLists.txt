# node_test measures allocation-heavy paths; with jemalloc where there is one
# (there is none on Android, for one).
find_library(JEMALLOC_LIB jemalloc)

add_executable(node_test node_test.cpp)
target_link_libraries(node_test PRIVATE lux::communication::node)
if(JEMALLOC_LIB)
	target_link_libraries(node_test PRIVATE ${JEMALLOC_LIB})
endif()

add_executable(node_simple_test simple_test.cpp)
target_link_libraries(node_simple_test PRIVATE lux::communication::node)

add_executable(seq_order_test seq_order_test.cpp)
target_link_libraries(seq_order_test PRIVATE lux::communication::node)

add_executable(seq_order_wakeup_test seq_order_wakeup_test.cpp)
target_link_libraries(seq_order_wakeup_test PRIVATE lux::communication::node)

add_executable(discovery_test discovery_test.cpp)
target_link_libraries(discovery_test PRIVATE lux::communication::node)
target_include_directories(discovery_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(shm_transport_test shm_transport_test.cpp)
target_link_libraries(shm_transport_test PRIVATE lux::communication::node)
target_include_directories(shm_transport_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(loopback_optimization_test loopback_optimization_test.cpp)
target_link_libraries(loopback_optimization_test PRIVATE lux::communication::node)
target_include_directories(loopback_optimization_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(net_transport_test net_transport_test.cpp)
target_link_libraries(net_transport_test PRIVATE lux::communication::node)
target_include_directories(net_transport_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(unified_transport_test unified_transport_test.cpp)
target_link_libraries(unified_transport_test PRIVATE lux::communication::node)
target_include_directories(unified_transport_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(qos_test qos_test.cpp)
target_link_libraries(qos_test PRIVATE lux::communication::node)
target_include_directories(qos_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(lifecycle_test lifecycle_test.cpp)
target_link_libraries(lifecycle_test PRIVATE lux::communication::node)

# The network path between two processes, over loopback sockets only.
add_executable(net_path_test net_path_test.cpp)
target_link_libraries(net_path_test PRIVATE lux::communication::node)
target_include_directories(net_path_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

# Not a test: prints what the path between two processes costs.
add_executable(shm_benchmark_test shm_benchmark_test.cpp)
target_link_libraries(shm_benchmark_test PRIVATE lux::communication::node)
target_include_directories(shm_benchmark_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)
if(WIN32)
    target_link_libraries(shm_benchmark_test PRIVATE psapi)
endif()

add_executable(timeorder_executor_test timeorder_executor_test.cpp)
target_link_libraries(timeorder_executor_test PRIVATE lux::communication::node lux::communication::builtin_msgs)
target_include_directories(timeorder_executor_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(executor_benchmark_test executor_benchmark_test.cpp)
target_link_libraries(executor_benchmark_test PRIVATE lux::communication::node)

add_executable(executor_feature_test executor_feature_test.cpp)
target_link_libraries(executor_feature_test PRIVATE lux::communication::node)
# Private headers: EventCount and Gate are tested by themselves.
target_include_directories(executor_feature_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

add_executable(cross_process_shm_test cross_process_shm_test.cpp)
target_link_libraries(cross_process_shm_test PRIVATE lux::communication::node)
target_include_directories(cross_process_shm_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)

# Which encoding two processes settle on (toy formats registered through codec).
add_executable(encoding_test encoding_test.cpp)
target_link_libraries(encoding_test PRIVATE lux::communication::node)
target_include_directories(encoding_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pinclude)


# ── What a user sees ──
# Built with the public include path alone.  all_public_headers.hpp includes
# every header under include/, so a public header that needs a private one
# does not compile; the program then uses the library through them.
file(GLOB_RECURSE _public_headers RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/../include
     CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../include/*.hpp)
list(SORT _public_headers)
set(_all_public_headers "// Written by CMake (node/test/CMakeLists.txt): every public header of the node component.\n")
foreach(_header ${_public_headers})
    string(APPEND _all_public_headers "#include <${_header}>\n")
endforeach()
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/public_headers/all_public_headers.hpp
     CONTENT "${_all_public_headers}" @ONLY)
add_executable(public_headers_test public_headers_test.cpp)
target_include_directories(public_headers_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/public_headers)
target_link_libraries(public_headers_test PRIVATE lux::communication::node)
add_test(NAME public_headers_test COMMAND public_headers_test)

# The examples of node/README.md, compiled and run: with the public include path alone.
add_executable(readme_examples_test readme_examples_test.cpp)
target_link_libraries(readme_examples_test PRIVATE lux::communication::node)
add_test(NAME readme_examples_test COMMAND readme_examples_test)

# The headers that are the library's own business stay out of include/.
foreach(_internal ReorderBuffer SeqSet Gate EventCount TopicBase)
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../include/lux/communication/detail/${_internal}.hpp)
        message(FATAL_ERROR "node/include/lux/communication/detail/${_internal}.hpp: belongs in pinclude/")
    endif()
endforeach()
