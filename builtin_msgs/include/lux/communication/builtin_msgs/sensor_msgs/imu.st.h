#pragma once
#include "lux/communication/builtin_msgs/geometry_msgs/quaternion.st.h"
#include "lux/communication/builtin_msgs/common_msgs/matrix3.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector3.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::sensor_msgs
{
	struct LUX_MSG_STRUCT(Imu) ImuS
	{
		LUX_MSG_FIELD(6) geometry_msgs::QuaternionS	orientation;
		LUX_MSG_FIELD(7) common_msgs::Matrix3S		orientation_covariance;
		LUX_MSG_FIELD(8) common_msgs::Vector3S		angular_velocity;
		LUX_MSG_FIELD(9) common_msgs::Matrix3S		angular_velocity_covariance;
		LUX_MSG_FIELD(10) common_msgs::Vector3S		linear_acceleration;
		LUX_MSG_FIELD(11) common_msgs::Matrix3S		linear_acceleration_covariance;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/imu.meta.h"
#endif
