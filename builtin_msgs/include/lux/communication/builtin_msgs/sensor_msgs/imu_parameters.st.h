#pragma once
#include "lux/communication/builtin_msgs/geometry_msgs/transform.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::sensor_msgs
{
	struct LUX_MSG_STRUCT(ImuParameters) ImuParametersS
	{
		LUX_MSG_FIELD(1) geometry_msgs::TransformS	extrinsics;
		LUX_MSG_FIELD(2) double						rate_hz;                     // IMU data rate [Hz]
		LUX_MSG_FIELD(3) double						gyroscope_noise_density;     // Gyroscope noise density [rad/s/sqrt(Hz)]
		LUX_MSG_FIELD(4) double						gyroscope_random_walk;       // Gyroscope random walk [rad/s^2/sqrt(Hz)]
		LUX_MSG_FIELD(5) double						accelerometer_noise_density; // Accelerometer noise density [m/s^2/sqrt(Hz)]
		LUX_MSG_FIELD(6) double						accelerometer_random_walk;   // Accelerometer random walk [m/s^3/sqrt(Hz)]
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/imu_parameters.meta.h"
#endif
