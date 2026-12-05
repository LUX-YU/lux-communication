#pragma once
#include "lux/communication/builtin_msgs/common_msgs/timestamp.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/navsat.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::sensor_msgs
{
	struct LUX_MSG_STRUCT(NavsatStamped) NavsatStampedS
	{
		LUX_MSG_FIELD(1) common_msgs::TimestampS  timestamp;
		LUX_MSG_FIELD(2) NavsatS					 navsat;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/navsat_stamped.meta.h"
#endif
