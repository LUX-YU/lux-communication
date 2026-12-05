#include "lux/communication/codec/protobuf/builtin.hpp"
#include "lux/communication/builtin_msgs/sensor_msgs/image.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image.pb.h"

namespace lux::communication::codec::protobuf
{

	// The message may come from another machine: assign() takes nothing it
	// says on trust, and leaves the image empty when its data is not exactly
	// what its shape calls for.
	void Converter<builtin_msgs::sensor_msgs::ImageS>::fromWire(const Message& in, builtin_msgs::sensor_msgs::ImageS& out)
	{
		out.assign(in.width(), in.height(), in.channels(), in.element_size(), in.data().data(), in.data().size());
	}

	void Converter<builtin_msgs::sensor_msgs::ImageS>::toWire(const builtin_msgs::sensor_msgs::ImageS& in, Message& out)
	{
		out.set_width(in.width());
		out.set_height(in.height());
		out.set_channels(in.channels());
		out.set_element_size(in.elementSize());

		// assign() keeps the string's storage when it is large enough already.
		if (const size_t bytes = in.sizeBytes())
		{
			out.mutable_data()->assign(static_cast<const char*>(in.data()), bytes);
		}
		else
		{
			out.mutable_data()->clear();
		}
	}
}
