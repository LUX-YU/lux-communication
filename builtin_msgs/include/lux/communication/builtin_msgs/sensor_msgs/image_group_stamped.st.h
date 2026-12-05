#pragma once
#include "image_group.st.h"
#include "lux/communication/builtin_msgs/common_msgs/timestamp.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::sensor_msgs
{
	struct LUX_MSG_STRUCT(ImageGroupStamped) ImageGroupStampedS
	{
		LUX_MSG_FIELD(6) common_msgs::TimestampS timestamp;
		LUX_MSG_FIELD(7) ImageGroupS				images;
	};

	/// Always two images.  The numbers of its fields are the group's: as
	/// protobuf, a pair is what a group of two is.
	struct LUX_MSG_STRUCT(ImagePairStamped) ImagePairStampedS
	{
		LUX_MSG_FIELD(6) common_msgs::TimestampS timestamp;
		LUX_MSG_FIELD(7) ImagePairS				images;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/image_group_stamped.meta.h"
#endif

