#include <algorithm>

#include "lux/communication/codec/protobuf/builtin.hpp"
#include "lux/communication/builtin_msgs/common_msgs/vectorn.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vectorn.pb.h"

namespace lux::communication::codec::protobuf
{

	void Converter<builtin_msgs::common_msgs::VectorNS>::fromWire(const Message& in, builtin_msgs::common_msgs::VectorNS& out)
	{
		out.resize(in.data_size());
		std::copy(in.data().begin(), in.data().end(), out.data());
	}

	void Converter<builtin_msgs::common_msgs::VectorNS>::toWire(const builtin_msgs::common_msgs::VectorNS& in, Message& out)
	{
		out.mutable_data()->Clear();
		out.mutable_data()->Add(in.data(), in.data() + in.size());
	}
}
