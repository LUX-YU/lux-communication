#pragma once
#include "lux/communication/builtin_msgs/common_msgs/vector3.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::geometry_msgs
{
	// linear velocity and angular velocity
	struct LUX_MSG_STRUCT(Twist) TwistS
	{
		LUX_MSG_FIELD(1) common_msgs::Vector3S linear;
		LUX_MSG_FIELD(2) common_msgs::Vector3S angular;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/geometry_msgs/twist.meta.h"
#endif
