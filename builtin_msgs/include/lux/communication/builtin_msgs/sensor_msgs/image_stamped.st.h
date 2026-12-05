#pragma once
#include "image.st.h"
#include "lux/communication/builtin_msgs/common_msgs/timestamp.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::sensor_msgs
{
	struct LUX_MSG_STRUCT(ImageStamped) ImageStampedS
	{
		LUX_MSG_FIELD(6) common_msgs::TimestampS timestamp;
		LUX_MSG_FIELD(7) ImageS					image;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/image_stamped.meta.h"
#endif
