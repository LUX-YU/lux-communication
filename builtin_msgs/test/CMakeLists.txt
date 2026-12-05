# The structs as their own bytes: needs nothing but the structs.
# (samples.hpp, next to it, is shared with the tests of the wire formats.)
add_executable(
	native_test
	native_test.cpp
)

target_link_libraries(
	native_test
	PRIVATE
	lux::communication::builtin_msgs
)
add_test(NAME native_test COMMAND native_test)
