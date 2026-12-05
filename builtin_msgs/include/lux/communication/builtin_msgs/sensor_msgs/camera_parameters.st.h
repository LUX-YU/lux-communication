#pragma once
#include "lux/communication/builtin_msgs/common_msgs/matrix3.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector2.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector5.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/transform.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::sensor_msgs
{
	struct LUX_MSG_STRUCT(CameraParameters) CameraParametersS
	{
		LUX_MSG_SKIP common_msgs::Vector2S		resolution; // not a field of the message: the wire formats leave it out (only the native bytes of the struct, between processes of one machine, carry it)
		LUX_MSG_FIELD(1) common_msgs::Matrix3S		intrinsics;
		LUX_MSG_FIELD(2) geometry_msgs::TransformS	extrinsics;
		LUX_MSG_FIELD(3) common_msgs::Vector5S		distortion;

		double fx() const noexcept
		{
			return intrinsics(0, 0);
		}

		double fy() const noexcept
		{
			return intrinsics(1, 1);
		}

		double cx() const noexcept
		{
			return intrinsics(0, 2);
		}

		double cy() const noexcept
		{
			return intrinsics(1, 2);
		}
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/camera_parameters.meta.h"
#endif
