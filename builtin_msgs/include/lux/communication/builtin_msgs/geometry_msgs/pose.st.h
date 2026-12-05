#pragma once
#include "point.st.h"
#include "quaternion.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::geometry_msgs
{
	struct LUX_MSG_STRUCT(Pose) PoseS
	{
		LUX_MSG_FIELD(1) PointS		position;
		LUX_MSG_FIELD(2) QuaternionS	orientation;

		Eigen::Matrix4d SE3() const
		{
			Eigen::Matrix4d mat = Eigen::Matrix4d::Identity();
			mat.block<3, 1>(0, 3) = position;
			mat.block<3, 3>(0, 0) = orientation.toRotationMatrix();
			return mat;
		}
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/geometry_msgs/pose.meta.h"
#endif
