// Round trip of every built-in message through its flatbuffers form.
//
// For one sample of each message, in which no field is zero:
//   1. written into a buffer, the buffer verifies;
//   2. read back, the struct is the sample (a converter that leaves a field
//      out, or reads it from another one's place, is caught here: the field
//      would come out as zero, or as its neighbour).
// Then buffers that are not a message — cut short, damaged — must be refused
// by the verifier or read without touching anything outside them; and
// messages that verify but do not hold together convert to empty values.
// Last, the same through the functions the component offers the
// communication library (flatbuffersBindings()).
//
// Most converters and .fbs files are generated from the structs
// when the library is built; the leaf types they are built from are hand-written.
// Both kinds go through the same check.
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <flatbuffers/flatbuffers.h>

#include <lux/communication/codec/flatbuffers.hpp>

#include "lux/communication/builtin_msgs/common_msgs/timestamp.fb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/accel.fb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/pose.fb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/pose_stamped.fb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/transform.fb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/transform_stamped.fb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/twist.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/camera_parameters.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_group_stamped.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_stamped.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu_parameters.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu_stamped.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/navsat.fb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/navsat_stamped.fb_conv.h"

#include "samples.hpp"

using namespace test_samples;
namespace codec = lux::communication::codec;
using codec::flatbuffers::Converter;

namespace
{
    int g_checks   = 0;
    int g_failures = 0;

    void check(bool ok, const std::string& what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failures;
            std::printf("  FAIL  %s\n", what.c_str());
        }
    }

    /// @p sample as a finished buffer whose root is its table.
    template <typename ST>
    std::vector<uint8_t> written(const ST& sample)
    {
        ::flatbuffers::FlatBufferBuilder builder;
        builder.Finish(codec::flatbuffers::pack(builder, sample));
        return {builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize()};
    }

    /// Verify, then read: what a receiver does.  From a buffer of exactly
    /// that size, so that a read past it is something a sanitizer sees.
    template <typename ST>
    bool readInto(ST& out, const uint8_t* bytes, size_t size)
    {
        using Table = typename Converter<ST>::Table;
        // new[] of 8-byte units: aligned as a flatbuffer wants to be read.
        std::vector<uint64_t> exact((size + 7) / 8);
        if (size)
            std::memcpy(exact.data(), bytes, size);
        const auto* at = reinterpret_cast<const uint8_t*>(exact.data());

        ::flatbuffers::Verifier verifier(at, size);
        if (!verifier.VerifyBuffer<Table>(nullptr))
            return false;
        Converter<ST>::unpack(::flatbuffers::GetRoot<Table>(at), out);
        return true;
    }

    template <typename ST>
    void roundTrip(const char* name, const ST& sample)
    {
        const std::vector<uint8_t> bytes = written(sample);
        ST back{};
        check(readInto(back, bytes.data(), bytes.size()), std::string(name) + ": verifies");
        check(same(sample, back), std::string(name) + ": comes back unchanged");

        // Into an object that already held something else.
        ST again = sample;
        check(readInto(again, bytes.data(), bytes.size()) && same(sample, again),
              std::string(name) + ": read over an object in use");
    }

    /// A type that is no table (a flatbuffers struct) cannot be the root of
    /// a buffer: it goes through as what a table would store for it.
    template <typename ST>
    void leafRoundTrip(const char* name, const ST& sample)
    {
        ::flatbuffers::FlatBufferBuilder builder;
        const auto stored = Converter<ST>::pack(builder, sample);
        ST back{};
        Converter<ST>::unpack(&stored, back);
        check(same(sample, back), std::string(name) + ": comes back unchanged");
    }

    template <typename ST>
    void refusesDamage(const char* name, const ST& sample)
    {
        const std::vector<uint8_t> bytes = written(sample);

        // Cut short anywhere: the verifier must say so.
        int accepted = 0;
        for (size_t size = 0; size < bytes.size(); ++size)
        {
            ST out{};
            if (readInto(out, bytes.data(), size))
                ++accepted;
        }
        check(accepted == 0, std::string(name) + ": refused when cut short (" + std::to_string(accepted) +
                                 " of " + std::to_string(bytes.size()) + " lengths accepted)");

        // Any one byte changed: refused, or read without leaving the buffer
        // (which only a sanitizer can tell; here it must not crash).
        int read = 0;
        for (size_t i = 0; i < bytes.size(); ++i)
        {
            std::vector<uint8_t> damaged = bytes;
            damaged[i] = static_cast<uint8_t>(~damaged[i]);
            ST out{};
            if (readInto(out, damaged.data(), damaged.size()))
                ++read;
        }
        check(true, std::string(name) + ": survives a damaged byte (" + std::to_string(read) + " of " +
                        std::to_string(bytes.size()) + " still read)");
    }

    // A message can come from another machine, so it can say anything about
    // itself.  One that verifies and still does not hold together converts
    // to an empty value.
    void incoherentMessages()
    {
        auto image = [](int width, int height, int channels, int element_size, size_t data_bytes)
        {
            ::flatbuffers::FlatBufferBuilder builder;
            const std::vector<uint8_t> pixels(data_bytes, 'x');
            const auto data = builder.CreateVector(pixels);
            builder.Finish(bm::sensor_msgs::fbs::CreateImage(builder, width, height, channels, element_size, data));
            return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
        };

        // An image that claims more pixels than it carries, and fewer.
        {
            sm::ImageS out = sampleImage(1); // a buffer of the claimed shape, to be let go of
            auto bytes = image(4, 3, 3, 1, 5);
            check(readInto(out, bytes.data(), bytes.size()) && isEmpty(out),
                  "Image with less data than its shape calls for: empty");
            bytes = image(4, 3, 3, 1, 37);
            check(readInto(out, bytes.data(), bytes.size()) && isEmpty(out),
                  "Image with more data than its shape calls for: empty");
            // And the same object takes a sound message afterwards.
            bytes = image(4, 3, 3, 1, 36);
            check(readInto(out, bytes.data(), bytes.size()) && out.width() == 4 && out.isLoaded() &&
                      static_cast<const char*>(out.data())[35] == 'x',
                  "Image: a sound message after an incoherent one");
        }
        // A negative side, and a shape whose size does not fit in memory.
        {
            sm::ImageS out;
            auto bytes = image(-4, 3, 3, 1, 36);
            check(readInto(out, bytes.data(), bytes.size()) && isEmpty(out), "Image with a negative width: empty");
            bytes = image(0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff, 36);
            check(readInto(out, bytes.data(), bytes.size()) && isEmpty(out), "Image whose size overflows: empty");
        }
        // An image without pixels is a sound message.
        {
            const auto bytes = written(sm::ImageS());
            sm::ImageS out = sampleImage(1);
            check(readInto(out, bytes.data(), bytes.size()) && isEmpty(out), "Image without pixels: empty");
        }
        // A pair's table is laid out as a group's (an array is a vector in
        // the buffer).  Read from a group of one, and of three.
        {
            sm::ImageGroupStampedS group;
            group.timestamp = sampleTimestamp();
            group.images.push_back(sampleImage(1));
            auto bytes = written(group);
            sm::ImagePairStampedS pair = sampleImagePair();
            check(readInto(pair, bytes.data(), bytes.size()) && same(pair.images[0], group.images[0]) &&
                      isEmpty(pair.images[1]) && pair.timestamp.secs == group.timestamp.secs,
                  "ImagePairStamped from one image: the second is empty");

            group.images.push_back(sampleImage(2));
            group.images.push_back(sampleImage(3));
            bytes = written(group);
            check(readInto(pair, bytes.data(), bytes.size()) && same(pair.images[0], group.images[0]) &&
                      same(pair.images[1], group.images[1]),
                  "ImagePairStamped from three images: the first two");
        }
        // A matrix whose data does not fill its shape.
        {
            ::flatbuffers::FlatBufferBuilder builder;
            const std::vector<double> one{1.0};
            const auto data = builder.CreateVector(one);
            builder.Finish(bm::common_msgs::fbs::CreateMatrixN(builder, 3, 3, data));
            cm::MatrixNS matrix(2, 2);
            check(readInto(matrix, builder.GetBufferPointer(), builder.GetSize()) && matrix.size() == 0,
                  "MatrixN with less data than rows x cols: empty");

            builder.Clear();
            const auto more = builder.CreateVector(one);
            builder.Finish(bm::common_msgs::fbs::CreateMatrixN(builder, 0xffffffffu, 0xffffffffu, more));
            check(readInto(matrix, builder.GetBufferPointer(), builder.GetSize()) && matrix.size() == 0,
                  "MatrixN whose size overflows: empty");
        }
    }

    /// The flatbuffers codec of @p ST under the message `<built-in root>.<name>`, if it has one.
    template <typename ST>
    const codec::Codec* codecOf(const std::string& name)
    {
        static std::vector<codec::Codec> found; // one per ST: what the pointer points into
        found = codec::boundCodecs<ST>("lux.communication.builtin_msgs." + name);
        return found.size() == 1 ? &found[0] : nullptr;
    }

    // What registering the format gives the communication library:
    // flatbuffers by its name, and for every message struct its codec, with
    // the fingerprint of its schema.
    void registration()
    {
        check(codec::registeredFormats().empty(), "no format is known before one is registered");
        check(!codecOf<sm::ImuS>("sensor_msgs.Imu"), "and no message has a codec");

        codec::registerFlatbuffers();
        codec::registerFlatbuffers(); // again: nothing changes
        check(codec::registeredFormats() == std::vector<codec::Format>{codec::kFlatbuffers},
              "flatbuffers is registered, once");
        check(codec::formatName(codec::kFlatbuffers) == "flatbuffers", "under its name");

        const int generated =
            !!codecOf<cm::TimestampS>("common_msgs.Timestamp") + !!codecOf<gm::AccelS>("geometry_msgs.Accel") +
            !!codecOf<gm::TwistS>("geometry_msgs.Twist") + !!codecOf<gm::PoseS>("geometry_msgs.Pose") +
            !!codecOf<gm::PoseStampedS>("geometry_msgs.PoseStamped") +
            !!codecOf<gm::TransformS>("geometry_msgs.Transform") +
            !!codecOf<gm::TransformStampedS>("geometry_msgs.TransformStamped") +
            !!codecOf<sm::CameraParametersS>("sensor_msgs.CameraParameters") + !!codecOf<sm::ImuS>("sensor_msgs.Imu") +
            !!codecOf<sm::ImuStampedS>("sensor_msgs.ImuStamped") +
            !!codecOf<sm::ImuParametersS>("sensor_msgs.ImuParameters") + !!codecOf<sm::NavsatS>("sensor_msgs.Navsat") +
            !!codecOf<sm::NavsatStampedS>("sensor_msgs.NavsatStamped") +
            !!codecOf<sm::ImageStampedS>("sensor_msgs.ImageStamped") +
            !!codecOf<sm::ImageGroupStampedS>("sensor_msgs.ImageGroupStamped") +
            !!codecOf<sm::ImagePairStampedS>("sensor_msgs.ImagePairStamped");
        check(generated == 16, "every message generated from its struct has its codec");
        check(!codecOf<sm::ImagePairStampedS>("sensor_msgs.ImageGroupStamped"),
              "a stamped pair is a message of its own, not the group");
        check(codecOf<sm::ImageS>("sensor_msgs.Image") != nullptr, "so has the image");
        // A codec is for one C++ type: its functions cast the message back to it.
        check(!codecOf<sm::ImuStampedS>("sensor_msgs.Imu"), "a message's codec is not another struct's");

        // Copies: codecOf's pointer is good until the next call for the same struct.
        const auto copy = [](const codec::Codec* c) { return c ? *c : codec::Codec{}; };
        const codec::Codec imu         = copy(codecOf<sm::ImuS>("sensor_msgs.Imu"));
        const codec::Codec imu_stamped = copy(codecOf<sm::ImuStampedS>("sensor_msgs.ImuStamped"));
        const codec::Codec timestamp   = copy(codecOf<cm::TimestampS>("common_msgs.Timestamp"));
        const codec::Codec plain_image = copy(codecOf<sm::ImageS>("sensor_msgs.Image"));
        const codec::Codec image       = copy(codecOf<sm::ImageStampedS>("sensor_msgs.ImageStamped"));
        const codec::Codec group       = copy(codecOf<sm::ImageGroupStampedS>("sensor_msgs.ImageGroupStamped"));
        const codec::Codec pair        = copy(codecOf<sm::ImagePairStampedS>("sensor_msgs.ImagePairStamped"));
        check(imu.id && image.id && group.id && pair.id, "each under its message's name");
        if (!imu.id || !image.id || !group.id || !pair.id)
            return;

        // The fingerprint is the schema's: other schemas, another encoding.
        check(imu.id.format() == codec::kFlatbuffers && !imu.in_place, "a flatbuffers encoding, not the struct's own bytes");
        check(imu.id != image.id, "different messages, different schemas");
        check(pair.id == group.id, "a pair and a group are in one schema file, and share its fingerprint");
        const std::set<uint64_t> distinct{imu.id.fingerprint(), imu_stamped.id.fingerprint(), timestamp.id.fingerprint(),
                                          plain_image.id.fingerprint(), image.id.fingerprint(), group.id.fingerprint()};
        check(distinct.size() == 6 && !distinct.contains(0), "every schema file has a fingerprint of its own");

        // measure, write, read.
        const sm::ImageStampedS sample{sampleTimestamp(), sampleImage(7, 2)};
        const size_t size = image.measure(&sample);
        check(size > 72 && size < 4096, "measures a stamped image");
        std::vector<uint64_t> storage(size / 8 + 2);
        auto* aligned = reinterpret_cast<uint8_t*>(storage.data());
        check(image.write(&sample, aligned, size), "writes it");
        check(!image.write(&sample, aligned, size - 1), "not into another size than measured");

        sm::ImageStampedS back;
        check(image.read(&back, aligned, size) && same(sample, back), "reads it back");

        // A transport hands the payload over wherever its header ends.
        std::memmove(aligned + 1, aligned, size);
        sm::ImageStampedS shifted;
        check(image.read(&shifted, aligned + 1, size) && same(sample, shifted), "also from an odd address");

        // What is not a message is refused.
        std::vector<uint8_t> noise(size, 0xA5);
        check(!image.read(&back, noise.data(), noise.size()), "refuses noise");
        check(!image.read(&back, aligned + 1, size / 2), "refuses half a message");
        check(!image.read(&back, aligned + 1, 0), "refuses nothing at all");

        // Two messages in a row through one thread's builder.
        const sm::ImuS imu_sample = sampleImu();
        const size_t imu_size = imu.measure(&imu_sample);
        std::vector<uint64_t> imu_storage(imu_size / 8 + 1);
        check(imu.write(&imu_sample, imu_storage.data(), imu_size), "a second message after the first");
        sm::ImuS imu_back;
        check(imu.read(&imu_back, imu_storage.data(), imu_size) && same(imu_sample, imu_back), "and it reads back");
    }
} // namespace

int main()
{
    // Leaf types that are flatbuffers structs (hand-written converters).
    leafRoundTrip<cm::Vector2S>("Vector2", cm::Vector2S(1.5, -2.5));
    leafRoundTrip<cm::Vector3S>("Vector3", sampleVec(1));
    leafRoundTrip<cm::Vector4S>("Vector4", cm::Vector4S(1.5, -2.5, 3.5, -4.5));
    {
        cm::Vector5S v;
        v << 0.1, -0.2, 0.3, -0.4, 0.5;
        leafRoundTrip<cm::Vector5S>("Vector5", v);
    }
    leafRoundTrip<cm::Matrix3S>("Matrix3", sampleMat(1));
    {
        Eigen::Matrix4d m;
        m << 1, -2, 3, -4, 5, -6, 7, -8, 9, -10, 11, -12, 13, -14, 15, -16;
        leafRoundTrip<Eigen::Matrix4d>("Matrix4", m);
    }
    leafRoundTrip<gm::QuaternionS>("Quaternion", sampleQuat());

    // Leaf types that are tables.
    {
        cm::VectorNS v(7);
        v << 1, -2, 3, -4, 5, -6, 7;
        roundTrip<cm::VectorNS>("VectorN", v);
        roundTrip<cm::VectorNS>("VectorN (empty)", cm::VectorNS());
    }
    {
        cm::MatrixNS m(2, 3);
        m << 1.5, -2.5, 3.5, -4.5, 5.5, -6.5;
        roundTrip<cm::MatrixNS>("MatrixN", m);
    }
    roundTrip("Image", sampleImage(1));
    roundTrip("Image (16-bit)", sampleImage(2, 2));
    roundTrip("Image (no pixels)", sm::ImageS());

    // Messages generated from their structs.
    roundTrip("Timestamp", sampleTimestamp());
    roundTrip<gm::AccelS>("Accel", {sampleVec(1), sampleVec(2)});
    roundTrip<gm::TwistS>("Twist", {sampleVec(3), sampleVec(4)});
    roundTrip("Pose", samplePose());
    roundTrip<gm::PoseStampedS>("PoseStamped", {sampleTimestamp(), samplePose()});
    roundTrip("Transform", sampleTransform());
    roundTrip<gm::TransformStampedS>("TransformStamped", {sampleTimestamp(), sampleTransform()});
    roundTrip("CameraParameters", sampleCamera());
    roundTrip("Imu", sampleImu());
    roundTrip<sm::ImuStampedS>("ImuStamped", {sampleTimestamp(), sampleImu()});
    roundTrip("ImuParameters", sampleImuParameters());
    roundTrip("Navsat", sampleNavsat());
    roundTrip<sm::NavsatStampedS>("NavsatStamped", {sampleTimestamp(), sampleNavsat()});
    roundTrip<sm::ImageStampedS>("ImageStamped", {sampleTimestamp(), sampleImage(7, 2)});
    roundTrip("ImageGroupStamped", sampleImageGroup());
    roundTrip<sm::ImageGroupStampedS>("ImageGroupStamped (no images)", {sampleTimestamp(), {}});

    // A std::array field: always two images.
    roundTrip("ImagePairStamped", sampleImagePair());

    // What is no field of the message does not travel: it is left as it was.
    {
        const auto bytes = written(sampleCamera());
        sm::CameraParametersS back;
        back.resolution = {1, 2};
        readInto(back, bytes.data(), bytes.size());
        check(back.resolution == cm::Vector2S(1, 2), "CameraParameters: the resolution is not in the message");
    }

    refusesDamage("Imu", sampleImu());
    refusesDamage<sm::NavsatStampedS>("NavsatStamped", {sampleTimestamp(), sampleNavsat()});
    refusesDamage<sm::ImageStampedS>("ImageStamped", {sampleTimestamp(), sampleImage(7, 2)});
    refusesDamage("ImageGroupStamped", sampleImageGroup());
    refusesDamage("ImagePairStamped", sampleImagePair());

    incoherentMessages();
    registration();

    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
