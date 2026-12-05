#pragma once
/// protobuf::Converter for the types the built-in messages are built from:
/// the Eigen aliases of builtin_msgs and images (defined in codec/protobuf/src).
/// A generated <message>.pb_conv.h includes this when a field of its struct
/// is one of them; messages without such fields do without it, and so
/// without Eigen.

#include <Eigen/Core>

#include <lux/communication/codec/protobuf/converter.hpp>
#include <lux/communication/codec/protobuf/visibility.h>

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

#include "lux/communication/builtin_msgs/common_msgs/matrix3.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/matrix4.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/matrixn.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vector2.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vector3.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vector4.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vector5.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vectorn.pb.h"
#include "lux/communication/builtin_msgs/geometry_msgs/quaternion.pb.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image.pb.h"

LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::common_msgs::Vector2S,
                                lux::communication::builtin_msgs::common_msgs::Vector2);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::common_msgs::Vector3S,
                                lux::communication::builtin_msgs::common_msgs::Vector3); // also geometry_msgs::PointS: the same type
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::common_msgs::Vector4S,
                                lux::communication::builtin_msgs::common_msgs::Vector4);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::common_msgs::Vector5S,
                                lux::communication::builtin_msgs::common_msgs::Vector5);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::common_msgs::VectorNS,
                                lux::communication::builtin_msgs::common_msgs::VectorN);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::common_msgs::Matrix3S,
                                lux::communication::builtin_msgs::common_msgs::Matrix3);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, Eigen::Matrix4d,
                                lux::communication::builtin_msgs::common_msgs::Matrix4);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::common_msgs::MatrixNS,
                                lux::communication::builtin_msgs::common_msgs::MatrixN);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::geometry_msgs::QuaternionS,
                                lux::communication::builtin_msgs::geometry_msgs::Quaternion);
LUX_PROTOBUF_CONVERTER_EXPORTED(LUX_CODEC_PROTOBUF_PUBLIC, lux::communication::builtin_msgs::sensor_msgs::ImageS,
                                lux::communication::builtin_msgs::sensor_msgs::Image);
