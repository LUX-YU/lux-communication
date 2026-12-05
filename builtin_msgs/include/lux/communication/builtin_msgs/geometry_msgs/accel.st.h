#pragma once
#include "lux/communication/builtin_msgs/common_msgs/vector3.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::geometry_msgs
{
	struct LUX_MSG_STRUCT(Accel) AccelS
	{
		LUX_MSG_FIELD(1) common_msgs::Vector3S linear;
		LUX_MSG_FIELD(2) common_msgs::Vector3S angular;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/geometry_msgs/accel.meta.h"
#endif
