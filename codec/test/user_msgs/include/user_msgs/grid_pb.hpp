#pragma once
// Written by hand: GridS <-> its protobuf class.  (The conversions of the
// message structs are generated, and use this for their GridS fields; the
// type table says where it is.  Its two functions are in src/grid_pb.cpp.)
#include <lux/communication/codec/protobuf/converter.hpp>

#include "user_msgs/grid.hpp"
#include "user_msgs/grid.pb.h"

LUX_PROTOBUF_CONVERTER(user_msgs::GridS, user_msgs::Grid);
