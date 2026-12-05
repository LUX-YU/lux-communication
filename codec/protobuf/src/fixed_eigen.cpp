// The fixed-size Eigen types as protobuf: a message with one double field for
// every coefficient (proto/…/vector3.proto and the like).  All of them are
// converted by the two functions below, which are told the fields.
#include "lux/communication/codec/protobuf/builtin.hpp"

namespace lux::communication::codec::protobuf
{
	namespace
	{
		// The fields are named in the order Eigen stores the coefficients —
		// a matrix column by column: (0,0) (1,0) (2,0) (0,1) … — as template
		// arguments, so that each is an ordinary inlined call.

		template <typename PB, double (PB::*... Get)() const>
		void read(const PB& in, double* out)
		{
			((*out++ = (in.*Get)()), ...);
		}

		template <typename PB, void (PB::*... Set)(double)>
		void write(const double* in, PB& out)
		{
			((out.*Set)(*in++), ...);
		}
	} // namespace

	namespace common_msgs   = builtin_msgs::common_msgs;
	namespace geometry_msgs = builtin_msgs::geometry_msgs;

	// ── Vectors ──

	void Converter<common_msgs::Vector2S>::fromWire(const Message& in, common_msgs::Vector2S& out)
	{
		read<Message, &Message::x, &Message::y>(in, out.data());
	}
	void Converter<common_msgs::Vector2S>::toWire(const common_msgs::Vector2S& in, Message& out)
	{
		write<Message, &Message::set_x, &Message::set_y>(in.data(), out);
	}

	void Converter<common_msgs::Vector3S>::fromWire(const Message& in, common_msgs::Vector3S& out)
	{
		read<Message, &Message::x, &Message::y, &Message::z>(in, out.data());
	}
	void Converter<common_msgs::Vector3S>::toWire(const common_msgs::Vector3S& in, Message& out)
	{
		write<Message, &Message::set_x, &Message::set_y, &Message::set_z>(in.data(), out);
	}

	void Converter<common_msgs::Vector4S>::fromWire(const Message& in, common_msgs::Vector4S& out)
	{
		read<Message, &Message::x, &Message::y, &Message::z, &Message::w>(in, out.data());
	}
	void Converter<common_msgs::Vector4S>::toWire(const common_msgs::Vector4S& in, Message& out)
	{
		write<Message, &Message::set_x, &Message::set_y, &Message::set_z, &Message::set_w>(in.data(), out);
	}

	void Converter<common_msgs::Vector5S>::fromWire(const Message& in, common_msgs::Vector5S& out)
	{
		read<Message, &Message::x, &Message::y, &Message::z, &Message::a, &Message::b>(in, out.data());
	}
	void Converter<common_msgs::Vector5S>::toWire(const common_msgs::Vector5S& in, Message& out)
	{
		write<Message, &Message::set_x, &Message::set_y, &Message::set_z, &Message::set_a, &Message::set_b>(in.data(), out);
	}

	// ── A quaternion: Eigen keeps x, y, z, w ──

	void Converter<geometry_msgs::QuaternionS>::fromWire(const Message& in, geometry_msgs::QuaternionS& out)
	{
		read<Message, &Message::x, &Message::y, &Message::z, &Message::w>(in, out.coeffs().data());
	}
	void Converter<geometry_msgs::QuaternionS>::toWire(const geometry_msgs::QuaternionS& in, Message& out)
	{
		write<Message, &Message::set_x, &Message::set_y, &Message::set_z, &Message::set_w>(in.coeffs().data(), out);
	}

	// ── Matrices.  Matrix3's row r is x<r+1> y<r+1> z<r+1>; Matrix4's coefficient (r, c) is m<r><c> ──

	void Converter<common_msgs::Matrix3S>::fromWire(const Message& in, common_msgs::Matrix3S& out)
	{
		read<Message, &Message::x1, &Message::x2, &Message::x3,
		              &Message::y1, &Message::y2, &Message::y3,
		              &Message::z1, &Message::z2, &Message::z3>(in, out.data());
	}
	void Converter<common_msgs::Matrix3S>::toWire(const common_msgs::Matrix3S& in, Message& out)
	{
		write<Message, &Message::set_x1, &Message::set_x2, &Message::set_x3,
		               &Message::set_y1, &Message::set_y2, &Message::set_y3,
		               &Message::set_z1, &Message::set_z2, &Message::set_z3>(in.data(), out);
	}

	void Converter<Eigen::Matrix4d>::fromWire(const Message& in, Eigen::Matrix4d& out)
	{
		read<Message, &Message::m00, &Message::m10, &Message::m20, &Message::m30,
		              &Message::m01, &Message::m11, &Message::m21, &Message::m31,
		              &Message::m02, &Message::m12, &Message::m22, &Message::m32,
		              &Message::m03, &Message::m13, &Message::m23, &Message::m33>(in, out.data());
	}
	void Converter<Eigen::Matrix4d>::toWire(const Eigen::Matrix4d& in, Message& out)
	{
		write<Message, &Message::set_m00, &Message::set_m10, &Message::set_m20, &Message::set_m30,
		               &Message::set_m01, &Message::set_m11, &Message::set_m21, &Message::set_m31,
		               &Message::set_m02, &Message::set_m12, &Message::set_m22, &Message::set_m32,
		               &Message::set_m03, &Message::set_m13, &Message::set_m23, &Message::set_m33>(in.data(), out);
	}
} // namespace lux::communication::codec::protobuf
