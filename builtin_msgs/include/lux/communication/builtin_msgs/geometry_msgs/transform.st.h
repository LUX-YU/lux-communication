#pragma once
#include "quaternion.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::geometry_msgs
{
	struct LUX_MSG_STRUCT(Transform) TransformS
	{
		LUX_MSG_FIELD(1) Eigen::Vector3d	translation;
		LUX_MSG_FIELD(2) QuaternionS		rotation;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/geometry_msgs/transform.meta.h"
#endif
