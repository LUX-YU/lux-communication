#include "lux/communication/codec/protobuf/builtin.hpp"
#include "lux/communication/builtin_msgs/common_msgs/matrixn.st.h"
#include "lux/communication/builtin_msgs/common_msgs/matrixn.pb.h"

// `data` holds the matrix row by row (as Matrix3 lists its fields), whatever
// order Eigen keeps it in.
namespace lux::communication::codec::protobuf
{

	void Converter<builtin_msgs::common_msgs::MatrixNS>::fromWire(const Message& in, builtin_msgs::common_msgs::MatrixNS& out)
	{
		const auto rows = static_cast<Eigen::Index>(in.rows());
		const auto cols = static_cast<Eigen::Index>(in.cols());

		// A message whose data does not fill rows x cols gives an empty matrix.
		if (static_cast<uint64_t>(in.rows()) * in.cols() != static_cast<uint64_t>(in.data_size()))
		{
			out.resize(0, 0);
			return;
		}

		out.resize(rows, cols);
		int next = 0;
		for (Eigen::Index r = 0; r < rows; ++r)
		{
			for (Eigen::Index c = 0; c < cols; ++c)
			{
				out(r, c) = in.data(next++);
			}
		}
	}

	void Converter<builtin_msgs::common_msgs::MatrixNS>::toWire(const builtin_msgs::common_msgs::MatrixNS& in, Message& out)
	{
		out.set_rows(static_cast<uint32_t>(in.rows()));
		out.set_cols(static_cast<uint32_t>(in.cols()));

		auto* data = out.mutable_data();
		data->Clear();
		data->Reserve(static_cast<int>(in.size()));
		for (Eigen::Index r = 0; r < in.rows(); ++r)
		{
			for (Eigen::Index c = 0; c < in.cols(); ++c)
			{
				data->Add(in(r, c));
			}
		}
	}
}
