#pragma once
#include <cstdint>
#include "lux/communication/message/msg_meta.hpp"

namespace lux::communication::builtin_msgs::common_msgs
{
	struct LUX_MSG_STRUCT(Timestamp) TimestampS
	{
		LUX_MSG_FIELD(1) uint64_t secs;
		LUX_MSG_FIELD(2) uint64_t nsecs;
	};

	constexpr void timestamp_from_ns(TimestampS& timestamp, uint64_t time_ns) noexcept
	{
		timestamp.secs  = time_ns / 1'000'000'000ull;
		timestamp.nsecs = time_ns % 1'000'000'000ull;
	}

	constexpr uint64_t timestamp_to_ns(const TimestampS& timestamp) noexcept
	{
		return timestamp.secs * 1'000'000'000ull + timestamp.nsecs;
	}

	/// When a message with a member `timestamp` of this type was taken, for the
	/// executors that order by time (TimedMessage in the communication
	/// library's MessageTraits.hpp, which finds this by argument-dependent
	/// lookup).  Any struct with a TimestampS timestamp is ordered by it.
	constexpr uint64_t lux_message_time(const TimestampS& timestamp) noexcept
	{
		return timestamp_to_ns(timestamp);
	}
}

// What the structs above say of themselves to the libraries that carry them
// (generated from this header when the library is built; see builtin_msgs/README.md).
#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/common_msgs/timestamp.meta.h"
#endif
