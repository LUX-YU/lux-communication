#pragma once
#include "lux/communication/builtin_msgs/common_msgs/matrix3.st.h"
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::sensor_msgs
{
	enum class LUX_MSG_ENUM(Status, Navsat) EStatus
	{
		NO_FIX = 0,
		FIX,
		SBAS_FIX,
		GBAS_FIX
	};

	enum class LUX_MSG_ENUM(Service, Navsat) EService
	{
		UNKNOWN = 0,
		GPS,
		GLONASS,
		BEIDOU,
		GALILEO
	};

	struct LUX_MSG_STRUCT(Navsat) NavsatS
	{
		LUX_MSG_FIELD(6) common_msgs::Matrix3S position_covariance;

		LUX_MSG_FIELD(7) double  latitude;
		LUX_MSG_FIELD(8) double  longitude;
		LUX_MSG_FIELD(9) double  altitude;

		LUX_MSG_FIELD(10) EStatus  status;
		LUX_MSG_FIELD(11) EService service;
	};
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/navsat.meta.h"
#endif
