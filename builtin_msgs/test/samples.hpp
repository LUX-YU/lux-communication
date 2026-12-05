#pragma once
// One sample of every built-in message, shared by the tests of all formats.
// No field is zero, and neighbouring fields differ: a field that is left
// out, or that lands in another one's place, shows.
#include <array>
#include <concepts>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "lux/communication/message/native.hpp"
#include "lux/communication/message/native_eigen.hpp"

#include "lux/communication/builtin_msgs/common_msgs/matrix3.st.h"
#include "lux/communication/builtin_msgs/common_msgs/matrixn.st.h"
#include "lux/communication/builtin_msgs/common_msgs/timestamp.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector2.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector3.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector4.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vector5.st.h"
#include "lux/communication/builtin_msgs/common_msgs/vectorn.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/accel.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/point.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/pose.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/pose_stamped.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/quaternion.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/transform.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/transform_stamped.st.h"
#include "lux/communication/builtin_msgs/geometry_msgs/twist.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/camera_parameters.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_group.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_group_stamped.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_stamped.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu_parameters.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu_stamped.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/navsat.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/navsat_stamped.st.h"

namespace test_samples
{
    namespace bm = lux::communication::builtin_msgs;
    namespace cm = bm::common_msgs;
    namespace gm = bm::geometry_msgs;
    namespace sm = bm::sensor_msgs;

    inline cm::TimestampS     sampleTimestamp() { return {1234567890123ull, 987654321ull}; }
    inline Eigen::Vector3d    sampleVec(double k) { return {1.5 * k, -2.25 * k, 3.125 * k}; }
    inline Eigen::Quaterniond sampleQuat() { return {0.5, -0.25, 0.75, 0.125}; } // w, x, y, z
    inline Eigen::Matrix3d    sampleMat(double k)
    {
        Eigen::Matrix3d m;
        m << 1.5 * k, 2.5 * k, 3.5 * k, 4.5 * k, 5.5 * k, 6.5 * k, 7.5 * k, 8.5 * k, 9.5 * k;
        return m;
    }
    inline gm::PoseS      samplePose() { return {sampleVec(2), sampleQuat()}; }
    inline gm::TransformS sampleTransform() { return {sampleVec(3), sampleQuat()}; }
    inline sm::ImuS       sampleImu()
    {
        return {sampleQuat(), sampleMat(1), sampleVec(4), sampleMat(2), sampleVec(5), sampleMat(3)};
    }
    inline sm::NavsatS sampleNavsat()
    {
        return {sampleMat(4), 31.25, 121.5, 12.75, sm::EStatus::SBAS_FIX, sm::EService::BEIDOU};
    }
    inline sm::ImuParametersS sampleImuParameters()
    {
        return {sampleTransform(), 200.0, 0.0125, 0.00025, 0.125, 0.0025};
    }
    inline sm::CameraParametersS sampleCamera()
    {
        sm::CameraParametersS camera;
        camera.resolution = {640, 480}; // no field of the message: travels only as the struct's own bytes
        camera.intrinsics = sampleMat(5);
        camera.extrinsics = sampleTransform();
        camera.distortion << 0.1, -0.2, 0.3, -0.4, 0.5;
        return camera;
    }

    /// `width` x `height` pixels of `channels` channels, `element_size` bytes
    /// each; every byte follows from `seed` and its position.
    inline sm::ImageS sampleImage(int seed, int element_size = 1, int width = 4, int height = 3, int channels = 3)
    {
        std::vector<unsigned char> pixels(static_cast<size_t>(width) * height * channels * element_size);
        for (size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = static_cast<unsigned char>(seed + 3 * i + 1);
        return sm::ImageS(width, height, channels, element_size, pixels.data());
    }

    inline bool isEmpty(const sm::ImageS& image)
    {
        return !image.isLoaded() && image.width() == 0 && image.height() == 0 && image.channels() == 0;
    }

    inline sm::ImageGroupStampedS sampleImageGroup()
    {
        sm::ImageGroupStampedS group;
        group.timestamp = sampleTimestamp();
        group.images.push_back(sampleImage(10));
        group.images.push_back(sampleImage(20, 2));
        return group;
    }
    inline sm::ImagePairStampedS sampleImagePair()
    {
        return {sampleTimestamp(), {sampleImage(30), sampleImage(40, 2)}};
    }

    // ── Comparing two values of a message ──
    //
    // By the fields of the message, one after the other.  (A struct's own
    // bytes would also compare the padding between the fields, and what is
    // no field of the message.)

    template <typename T>
    void canon(std::string& out, const T& value);

    struct CanonVisitor
    {
        std::string& out;
        template <typename F>
        void operator()(std::string_view, const F& field) { canon(out, field); }
    };

    inline void raw(std::string& out, const void* p, size_t n) { out.append(static_cast<const char*>(p), n); }

    template <typename T>
    struct IsEigenMatrix : std::false_type
    {
    };
    template <typename S, int R, int C, int O, int MR, int MC>
    struct IsEigenMatrix<Eigen::Matrix<S, R, C, O, MR, MC>> : std::true_type
    {
    };

    template <typename T>
    void canon(std::string& out, const T& value)
    {
        namespace native = lux::communication::message::native;
        if constexpr (native::Described<T>)
        {
            CanonVisitor visitor{out};
            lux_visit_fields(visitor, value);
        }
        else if constexpr (native::Bitwise<T> && !native::detail::IsArray<T>::value)
        {
            raw(out, &value, sizeof(T));
        }
        else if constexpr (native::detail::IsVector<T>::value || native::detail::IsArray<T>::value)
        {
            const uint64_t n = value.size();
            raw(out, &n, sizeof(n));
            for (const auto& item : value)
                canon(out, item);
        }
        else if constexpr (std::same_as<T, std::string>)
        {
            const uint64_t n = value.size();
            raw(out, &n, sizeof(n));
            out += value;
        }
        else if constexpr (IsEigenMatrix<T>::value)
        {
            const int64_t shape[2] = {value.rows(), value.cols()};
            raw(out, shape, sizeof(shape));
            raw(out, value.data(), static_cast<size_t>(value.size()) * sizeof(double));
        }
        else // an image
        {
            const int shape[4] = {value.width(), value.height(), value.channels(), value.elementSize()};
            raw(out, shape, sizeof(shape));
            const char loaded = value.isLoaded() ? 1 : 0;
            raw(out, &loaded, 1);
            raw(out, value.data(), value.sizeBytes());
        }
    }

    /// Whether @p a and @p b are the same message.
    template <typename T>
    bool same(const T& a, const T& b)
    {
        std::string ca, cb;
        canon(ca, a);
        canon(cb, b);
        return ca == cb;
    }
} // namespace test_samples
