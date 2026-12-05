// Round trip of every built-in message through its protobuf form.
//
// For one sample of each message, in which no field is zero:
//   1. converted to protobuf, every field the .proto declares is set
//      (a converter that leaves a field out is caught here);
//   2. serialized, parsed, converted back to a struct and to protobuf again,
//      the bytes are the same (a converter that does not read a field back is
//      caught here: the field would come out as zero).
// Then messages that do not hold together: they must convert to empty values.
//
// Most converters and .proto files are generated from the structs
// when the library is built; those of the leaf types they are built from are
// written by hand.
// Both kinds go through the same check.
#include <array>
#include <cstdio>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>

#include <lux/communication/codec/protobuf.hpp>

#include "samples.hpp"


#include "lux/communication/builtin_msgs/common_msgs/matrix3.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/matrixn.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/timestamp.pb_conv.h"
#include "lux/communication/builtin_msgs/common_msgs/vector2.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vector3.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vector4.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vector5.pb.h"
#include "lux/communication/builtin_msgs/common_msgs/vectorn.pb.h"
#include "lux/communication/builtin_msgs/geometry_msgs/accel.pb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/pose.pb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/pose_stamped.pb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/quaternion.pb.h"
#include "lux/communication/builtin_msgs/geometry_msgs/transform.pb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/transform_stamped.pb_conv.h"
#include "lux/communication/builtin_msgs/geometry_msgs/twist.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/camera_parameters.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image.pb.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_group_stamped.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_stamped.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu_parameters.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/imu_stamped.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/navsat.pb_conv.h"
#include "lux/communication/builtin_msgs/sensor_msgs/navsat_stamped.pb_conv.h"

namespace bm = lux::communication::builtin_msgs;
namespace cm = bm::common_msgs;
namespace gm = bm::geometry_msgs;
namespace sm = bm::sensor_msgs;
namespace codec = lux::communication::codec;
using namespace test_samples;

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

    // Declared by a .proto, with nothing on the C++ side to fill it from.
    const std::set<std::string> kFieldsWithoutMember = {
        "lux.communication.builtin_msgs.sensor_msgs.Image.type",
    };

    // The fields of `message`, at any depth, that carry no value.
    void collectUnset(const google::protobuf::Message& message, const std::string& path, std::vector<std::string>& unset)
    {
        const auto* descriptor = message.GetDescriptor();
        const auto* reflection = message.GetReflection();

        std::vector<const google::protobuf::FieldDescriptor*> set_fields;
        reflection->ListFields(message, &set_fields);
        const std::set<const google::protobuf::FieldDescriptor*> is_set(set_fields.begin(), set_fields.end());

        for (int i = 0; i < descriptor->field_count(); ++i)
        {
            const auto*       field = descriptor->field(i);
            const std::string name  = path + "." + std::string(field->name());

            if (!is_set.contains(field))
            {
                if (!kFieldsWithoutMember.contains(std::string(field->full_name())))
                    unset.push_back(name);
                continue;
            }
            if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE)
                continue;

            if (field->is_repeated())
            {
                for (int k = 0; k < reflection->FieldSize(message, field); ++k)
                    collectUnset(reflection->GetRepeatedMessage(message, field, k), name + "[" + std::to_string(k) + "]", unset);
            }
            else
            {
                collectUnset(reflection->GetMessage(message, field), name, unset);
            }
        }
    }

    // `PB` is the class the struct is to be written as: what its Converter says.
    template <typename ST, typename PB>
    void roundTrip(const char* name, const ST& sample)
    {
        static_assert(std::is_same_v<PB, codec::protobuf::MessageOf<ST>>, "the struct's protobuf class");
        PB pb;
        codec::protobuf::toWire(sample, pb);

        std::vector<std::string> unset;
        collectUnset(pb, name, unset);
        for (const auto& field : unset)
            check(false, field + " is not written by the converter");
        check(unset.empty(), std::string(name) + ": every field is written");

        const std::string bytes = pb.SerializeAsString();

        PB parsed;
        check(parsed.ParseFromString(bytes), std::string(name) + ": parses");

        ST back{};
        codec::protobuf::fromWire(parsed, back);
        PB again;
        codec::protobuf::toWire(back, again);
        check(again.SerializeAsString() == bytes, std::string(name) + ": comes back unchanged");
    }

    // A message can come from another machine, so it can say anything about
    // itself.  One that does not hold together converts to an empty value;
    // it never makes the converter read or write outside a buffer.
    void malformedMessages()
    {
        // An image that claims more pixels than it carries.
        {
            sm::Image pb;
            pb.set_width(4);
            pb.set_height(3);
            pb.set_channels(3);
            pb.set_element_size(1);
            pb.set_data(std::string(5, 'x'));
            sm::ImageS image = sampleImage(1); // a buffer of the claimed shape, to be let go of
            codec::protobuf::fromWire(pb, image);
            check(isEmpty(image), "Image with less data than its shape calls for: empty");

            pb.set_data(std::string(4 * 3 * 3 + 1, 'x'));
            codec::protobuf::fromWire(pb, image);
            check(isEmpty(image), "Image with more data than its shape calls for: empty");

            // And the same object takes a sound message afterwards.
            pb.set_data(std::string(4 * 3 * 3, 'x'));
            codec::protobuf::fromWire(pb, image);
            check(image.width() == 4 && image.height() == 3 && image.channels() == 3 && image.elementSize() == 1 &&
                      image.isLoaded() && static_cast<const char*>(image.data())[35] == 'x',
                  "Image: a sound message after a malformed one");

            // An element size of 0 is no image (one that leaves it out is not either).
            pb.set_element_size(0);
            codec::protobuf::fromWire(pb, image);
            check(isEmpty(image), "Image with no element size: empty");
        }
        // A negative side, and a shape whose size does not fit in memory.
        {
            sm::Image pb;
            pb.set_width(-4);
            pb.set_height(3);
            pb.set_channels(3);
            pb.set_data(std::string(36, 'x'));
            sm::ImageS image;
            codec::protobuf::fromWire(pb, image);
            check(isEmpty(image), "Image with a negative width: empty");

            pb.set_width(0x7fffffff);
            pb.set_height(0x7fffffff);
            pb.set_channels(0x7fffffff);
            pb.set_element_size(0x7fffffff);
            codec::protobuf::fromWire(pb, image);
            check(isEmpty(image), "Image whose size overflows: empty");
        }
        // An image without pixels is a sound message.
        {
            sm::Image    pb;
            sm::ImageS   image = sampleImage(1);
            codec::protobuf::fromWire(pb, image);
            check(isEmpty(image), "Image without pixels: empty");

            sm::Image written;
            codec::protobuf::toWire(sm::ImageS(), written);
            check(written.width() == 0 && written.data().empty(), "an empty image writes no data");
        }
        // A stamped pair that arrives with no image.
        {
            sm::ImagePairStamped stamped;
            codec::protobuf::toWire(sampleTimestamp(), *stamped.mutable_timestamp());
            sm::ImagePairStampedS stamped_pair{{}, {sampleImage(4), sampleImage(5)}};
            codec::protobuf::fromWire(stamped, stamped_pair);
            check(isEmpty(stamped_pair.images[0]) && isEmpty(stamped_pair.images[1]) && stamped_pair.timestamp.secs != 0,
                  "ImagePairStamped from no image: both are empty");

            // And with three: the first two.
            for (int n = 1; n <= 3; ++n)
                codec::protobuf::toWire(sampleImage(n), *stamped.add_images());
            codec::protobuf::fromWire(stamped, stamped_pair);
            check(same(stamped_pair.images[0], sampleImage(1)) && same(stamped_pair.images[1], sampleImage(2)),
                  "ImagePairStamped from three images: the first two");
        }
        // A pair is, in bytes, what a group of two is: the same fields under the same numbers.
        {
            sm::ImagePairStamped pair;
            codec::protobuf::toWire(sampleImagePair(), pair);
            sm::ImageGroupStamped group;
            sm::ImageGroupStampedS read;
            check(group.ParseFromString(pair.SerializeAsString()) && group.images_size() == 2, "a pair parses as a group");
            codec::protobuf::fromWire(group, read);
            check(read.images.size() == 2 && same(read.images[1], sampleImagePair().images[1]) &&
                      read.timestamp.secs == sampleImagePair().timestamp.secs,
                  "of its two images");
        }
        // A matrix whose data does not fill its shape.
        {
            cm::MatrixN pb;
            pb.set_rows(3);
            pb.set_cols(3);
            pb.add_data(1.0);
            cm::MatrixNS matrix(2, 2);
            codec::protobuf::fromWire(pb, matrix);
            check(matrix.size() == 0, "MatrixN with less data than rows x cols: empty");

            pb.set_rows(0xffffffffu);
            pb.set_cols(0xffffffffu);
            codec::protobuf::fromWire(pb, matrix);
            check(matrix.size() == 0, "MatrixN whose size overflows: empty");
        }
        // A converter fills the object it is given; what was in it goes.
        {
            sm::ImageGroupStampedS group;
            group.timestamp = sampleTimestamp();
            group.images.push_back(sampleImage(1));
            sm::ImageGroupStamped pb;
            codec::protobuf::toWire(group, pb);
            codec::protobuf::toWire(group, pb);
            check(pb.images_size() == 1, "converting twice into one message does not add up");
        }
    }

    /// How many codecs the message `<built-in root>.<name>` has for the struct ST.
    template <typename ST>
    size_t bound(const std::string& name)
    {
        return codec::boundCodecs<ST>("lux.communication.builtin_msgs." + name).size();
    }

    // What registering the format gives the communication library: protobuf
    // by its name, and for every message struct its protobuf codec.
    void registration()
    {
        check(codec::registeredFormats().empty(), "no format is known before one is registered");
        check(bound<sm::ImuS>("sensor_msgs.Imu") == 0, "and no message has a codec");

        codec::registerProtobuf();
        codec::registerProtobuf(); // again: nothing changes
        check(codec::registeredFormats() == std::vector<codec::Format>{codec::kProtobuf}, "protobuf is registered, once");
        check(codec::formatName(codec::kProtobuf) == "protobuf", "under its name");

        const size_t generated =
            bound<cm::TimestampS>("common_msgs.Timestamp") + bound<gm::AccelS>("geometry_msgs.Accel") +
            bound<gm::TwistS>("geometry_msgs.Twist") + bound<gm::PoseS>("geometry_msgs.Pose") +
            bound<gm::PoseStampedS>("geometry_msgs.PoseStamped") + bound<gm::TransformS>("geometry_msgs.Transform") +
            bound<gm::TransformStampedS>("geometry_msgs.TransformStamped") +
            bound<sm::CameraParametersS>("sensor_msgs.CameraParameters") + bound<sm::ImuS>("sensor_msgs.Imu") +
            bound<sm::ImuStampedS>("sensor_msgs.ImuStamped") + bound<sm::ImuParametersS>("sensor_msgs.ImuParameters") +
            bound<sm::NavsatS>("sensor_msgs.Navsat") + bound<sm::NavsatStampedS>("sensor_msgs.NavsatStamped") +
            bound<sm::ImageStampedS>("sensor_msgs.ImageStamped") +
            bound<sm::ImageGroupStampedS>("sensor_msgs.ImageGroupStamped") +
            bound<sm::ImagePairStampedS>("sensor_msgs.ImagePairStamped");
        check(generated == 16, "every message generated from its struct has its codec");
        check(bound<sm::ImageS>("sensor_msgs.Image") == 1, "so has the image");
        check(bound<sm::ImagePairStampedS>("sensor_msgs.ImageGroupStamped") == 0,
              "a stamped pair is a message of its own, not the group");
        check(bound<sm::ImuStampedS>("sensor_msgs.Imu") == 0, "a message's codec is not another struct's");

        const auto codecs = codec::boundCodecs<sm::ImageStampedS>("lux.communication.builtin_msgs.sensor_msgs.ImageStamped");
        if (codecs.empty())
            return;
        const codec::Codec& image = codecs[0];
        check(image.id == codec::EncodingId(codec::kProtobuf, 0),
              "protobuf needs no fingerprint: it reads other builds' messages");
        check(!image.in_place, "and is not the struct's own bytes");

        // measure, write, read.
        const sm::ImageStampedS sample{sampleTimestamp(), sampleImage(7, 2)};
        const size_t size = image.measure(&sample);
        check(size > 72 && size < 4096, "measures a stamped image");
        std::vector<char> wire(size);
        check(image.write(&sample, wire.data(), size), "writes it");
        check(!image.write(&sample, wire.data(), size - 1), "not into less than it measured");
        sm::ImageStampedS back;
        check(image.read(&back, wire.data(), size) && same(sample, back), "reads it back");

        // What is not a message is refused.
        const std::vector<char> noise(size, '\x0f');
        check(!image.read(&back, noise.data(), noise.size()), "refuses noise");
        check(!image.read(&back, wire.data(), size - 5), "refuses a message cut short");

        // A protobuf class can be the message itself.
        codec::bindProtobuf<sm::Imu>("lux.communication.builtin_msgs.sensor_msgs.Imu");
        const auto direct = codec::boundCodecs<sm::Imu>("lux.communication.builtin_msgs.sensor_msgs.Imu");
        check(direct.size() == 1, "a protobuf class is bound as it is");
        if (!direct.empty())
        {
            sm::Imu out;
            codec::protobuf::toWire(sampleImu(), out);
            const size_t n = direct[0].measure(&out);
            std::vector<char> bytes(n);
            sm::Imu in;
            check(n > 0 && direct[0].write(&out, bytes.data(), n) && direct[0].read(&in, bytes.data(), n) &&
                      in.SerializeAsString() == out.SerializeAsString(),
                  "and goes through its codec unchanged");
        }
    }
} // namespace

int main()
{
    // Leaf types (hand-written converters).
    roundTrip<cm::Vector2S, cm::Vector2>("Vector2", cm::Vector2S(1.5, -2.5));
    roundTrip<cm::Vector3S, cm::Vector3>("Vector3", sampleVec(1));
    roundTrip<cm::Vector4S, cm::Vector4>("Vector4", cm::Vector4S(1.5, -2.5, 3.5, -4.5));
    {
        cm::Vector5S v;
        v << 0.1, -0.2, 0.3, -0.4, 0.5;
        roundTrip<cm::Vector5S, cm::Vector5>("Vector5", v);
    }
    {
        cm::VectorNS v(7);
        v << 1, -2, 3, -4, 5, -6, 7;
        roundTrip<cm::VectorNS, cm::VectorN>("VectorN", v);
    }
    roundTrip<cm::Matrix3S, cm::Matrix3>("Matrix3", sampleMat(1));
    {
        cm::MatrixNS m(2, 3);
        m << 1.5, -2.5, 3.5, -4.5, 5.5, -6.5;
        roundTrip<cm::MatrixNS, cm::MatrixN>("MatrixN", m);
    }
    roundTrip<gm::QuaternionS, gm::Quaternion>("Quaternion", sampleQuat());
    roundTrip<sm::ImageS, sm::Image>("Image", sampleImage(1));
    roundTrip<sm::ImageS, sm::Image>("Image (16-bit)", sampleImage(2, 2));

    // Messages generated from their structs.
    roundTrip<cm::TimestampS, cm::Timestamp>("Timestamp", sampleTimestamp());
    roundTrip<gm::AccelS, gm::Accel>("Accel", {sampleVec(1), sampleVec(2)});
    roundTrip<gm::TwistS, gm::Twist>("Twist", {sampleVec(3), sampleVec(4)});
    roundTrip<gm::PoseS, gm::Pose>("Pose", samplePose());
    roundTrip<gm::PoseStampedS, gm::PoseStamped>("PoseStamped", {sampleTimestamp(), samplePose()});
    roundTrip<gm::TransformS, gm::Transform>("Transform", sampleTransform());
    roundTrip<gm::TransformStampedS, gm::TransformStamped>("TransformStamped", {sampleTimestamp(), sampleTransform()});
    roundTrip<sm::CameraParametersS, sm::CameraParameters>("CameraParameters", sampleCamera());
    roundTrip<sm::ImuS, sm::Imu>("Imu", sampleImu());
    roundTrip<sm::ImuStampedS, sm::ImuStamped>("ImuStamped", {sampleTimestamp(), sampleImu()});
    roundTrip<sm::ImuParametersS, sm::ImuParameters>("ImuParameters", sampleImuParameters());
    roundTrip<sm::NavsatS, sm::Navsat>("Navsat", sampleNavsat());
    roundTrip<sm::NavsatStampedS, sm::NavsatStamped>("NavsatStamped", {sampleTimestamp(), sampleNavsat()});
    roundTrip<sm::ImageStampedS, sm::ImageStamped>("ImageStamped", {sampleTimestamp(), sampleImage(7, 2)});
    roundTrip<sm::ImageGroupStampedS, sm::ImageGroupStamped>("ImageGroupStamped", sampleImageGroup());

    // A std::array field: always two images.
    roundTrip<sm::ImagePairStampedS, sm::ImagePairStamped>("ImagePairStamped", sampleImagePair());

    malformedMessages();
    registration();

    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
