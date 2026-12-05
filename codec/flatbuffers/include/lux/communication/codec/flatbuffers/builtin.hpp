#pragma once
/// flatbuffers::Converter for the types the built-in messages are built from:
/// the Eigen aliases of builtin_msgs and images.  A generated
/// <message>.fb_conv.h includes this when a field of its struct is one of
/// them; messages without such fields do without it, and so without Eigen.
#include <array>

#include <lux/communication/codec/flatbuffers/converter.hpp>
#include <lux/communication/codec/flatbuffers/visibility.h>

#include "lux/communication/builtin_msgs/common_msgs/matrix3.st.h"
#include "lux/communication/builtin_msgs/common_msgs/matrix4.st.h"
#include "lux/communication/builtin_msgs/common_msgs/matrixn.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector2.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector3.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector4.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector5.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vectorn.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/quaternion.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image.st.h"

#include "lux/communication/builtin_msgs/common_msgs/matrix3.fbs.h"
#include "lux/communication/builtin_msgs/common_msgs/matrix4.fbs.h"
#include "lux/communication/builtin_msgs/common_msgs/matrixn.fbs.h"
#include "lux/communication/builtin_msgs/common_msgs/vector2.fbs.h"
#include "lux/communication/builtin_msgs/common_msgs/vector3.fbs.h"
#include "lux/communication/builtin_msgs/common_msgs/vector4.fbs.h"
#include "lux/communication/builtin_msgs/common_msgs/vector5.fbs.h"
#include "lux/communication/builtin_msgs/common_msgs/vectorn.fbs.h"
#include "lux/communication/builtin_msgs/geometry_msgs/quaternion.fbs.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image.fbs.h"

namespace lux::communication::codec::flatbuffers
{
    // ── Fixed-size vectors and matrices: flatbuffers structs, stored inline ──

    template <>
    struct Converter<builtin_msgs::common_msgs::Vector2S>
    {
        using Stored = builtin_msgs::common_msgs::fbs::Vector2;
        static Stored pack(::flatbuffers::FlatBufferBuilder&, const builtin_msgs::common_msgs::Vector2S& in)
        {
            return Stored(in.x(), in.y());
        }
        static void unpack(const Stored* in, builtin_msgs::common_msgs::Vector2S& out)
        {
            if (in)
                out = builtin_msgs::common_msgs::Vector2S(in->x(), in->y());
            else
                out.setZero();
        }
    };

    template <>
    struct Converter<builtin_msgs::common_msgs::Vector3S> // also builtin_msgs::geometry_msgs::PointS: the same type
    {
        using Stored = builtin_msgs::common_msgs::fbs::Vector3;
        static Stored pack(::flatbuffers::FlatBufferBuilder&, const builtin_msgs::common_msgs::Vector3S& in)
        {
            return Stored(in.x(), in.y(), in.z());
        }
        static void unpack(const Stored* in, builtin_msgs::common_msgs::Vector3S& out)
        {
            if (in)
                out = builtin_msgs::common_msgs::Vector3S(in->x(), in->y(), in->z());
            else
                out.setZero();
        }
    };

    template <>
    struct Converter<builtin_msgs::common_msgs::Vector4S>
    {
        using Stored = builtin_msgs::common_msgs::fbs::Vector4;
        static Stored pack(::flatbuffers::FlatBufferBuilder&, const builtin_msgs::common_msgs::Vector4S& in)
        {
            return Stored(in.x(), in.y(), in.z(), in.w());
        }
        static void unpack(const Stored* in, builtin_msgs::common_msgs::Vector4S& out)
        {
            if (in)
                out = builtin_msgs::common_msgs::Vector4S(in->x(), in->y(), in->z(), in->w());
            else
                out.setZero();
        }
    };

    template <>
    struct Converter<builtin_msgs::common_msgs::Vector5S>
    {
        using Stored = builtin_msgs::common_msgs::fbs::Vector5;
        static Stored pack(::flatbuffers::FlatBufferBuilder&, const builtin_msgs::common_msgs::Vector5S& in)
        {
            return Stored(in(0), in(1), in(2), in(3), in(4));
        }
        static void unpack(const Stored* in, builtin_msgs::common_msgs::Vector5S& out)
        {
            if (in)
                out << in->x(), in->y(), in->z(), in->a(), in->b();
            else
                out.setZero();
        }
    };

    template <>
    struct Converter<builtin_msgs::geometry_msgs::QuaternionS>
    {
        using Stored = builtin_msgs::geometry_msgs::fbs::Quaternion;
        static Stored pack(::flatbuffers::FlatBufferBuilder&, const builtin_msgs::geometry_msgs::QuaternionS& in)
        {
            return Stored(in.x(), in.y(), in.z(), in.w());
        }
        static void unpack(const Stored* in, builtin_msgs::geometry_msgs::QuaternionS& out)
        {
            if (in)
                out = builtin_msgs::geometry_msgs::QuaternionS(in->w(), in->x(), in->y(), in->z());
            else
                out.coeffs().setZero();
        }
    };

    /// Row by row, as the schema says.
    template <>
    struct Converter<builtin_msgs::common_msgs::Matrix3S>
    {
        using Stored = builtin_msgs::common_msgs::fbs::Matrix3;
        static Stored pack(::flatbuffers::FlatBufferBuilder&, const builtin_msgs::common_msgs::Matrix3S& in)
        {
            std::array<double, 9> rows;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    rows[static_cast<size_t>(r * 3 + c)] = in(r, c);
            return Stored(::flatbuffers::span<const double, 9>(rows));
        }
        static void unpack(const Stored* in, builtin_msgs::common_msgs::Matrix3S& out)
        {
            if (!in)
            {
                out.setZero();
                return;
            }
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    out(r, c) = in->data()->Get(static_cast<::flatbuffers::uoffset_t>(r * 3 + c));
        }
    };

    template <>
    struct Converter<Eigen::Matrix4d>
    {
        using Stored = builtin_msgs::common_msgs::fbs::Matrix4;
        static Stored pack(::flatbuffers::FlatBufferBuilder&, const Eigen::Matrix4d& in)
        {
            std::array<double, 16> rows;
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c)
                    rows[static_cast<size_t>(r * 4 + c)] = in(r, c);
            return Stored(::flatbuffers::span<const double, 16>(rows));
        }
        static void unpack(const Stored* in, Eigen::Matrix4d& out)
        {
            if (!in)
            {
                out.setZero();
                return;
            }
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c)
                    out(r, c) = in->data()->Get(static_cast<::flatbuffers::uoffset_t>(r * 4 + c));
        }
    };
} // namespace lux::communication::codec::flatbuffers

// ── Types with dynamic data: tables (codec/flatbuffers/src) ──

/// A matrix whose data is not rows x cols values comes out empty.
LUX_FLATBUFFERS_CONVERTER_EXPORTED(LUX_CODEC_FLATBUFFERS_PUBLIC, lux::communication::builtin_msgs::common_msgs::MatrixNS,
                                   lux::communication::builtin_msgs::common_msgs::fbs::MatrixN);
LUX_FLATBUFFERS_CONVERTER_EXPORTED(LUX_CODEC_FLATBUFFERS_PUBLIC, lux::communication::builtin_msgs::common_msgs::VectorNS,
                                   lux::communication::builtin_msgs::common_msgs::fbs::VectorN);
/// An image whose data is not what its shape calls for comes out empty.
LUX_FLATBUFFERS_CONVERTER_EXPORTED(LUX_CODEC_FLATBUFFERS_PUBLIC, lux::communication::builtin_msgs::sensor_msgs::ImageS,
                                   lux::communication::builtin_msgs::sensor_msgs::fbs::Image);
