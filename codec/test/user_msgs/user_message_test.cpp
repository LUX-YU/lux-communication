/// Message structs that are not the library's own (user_msgs/reading.st.h),
/// through everything that is generated for them — the same as for the
/// built-in ones, by the same CMake functions, from outside the library:
///
///   their description      the name of the message, its fields; with those,
///                          the bytes they are between processes of one machine
///   protobuf, flatbuffers  (as far as this build has them) their schemas,
///                          conversions, and the function that registers the
///                          format and gives the messages their codecs
///
/// The structs use a type that is no message struct (GridS), which every
/// format was told about by hand.
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <lux/communication/codec/Registry.hpp>

#include "user_msgs/reading.st.h"

#ifdef LUX_HAVE_CODEC_PROTOBUF
#include <lux/communication/codec/protobuf.hpp>
#include "user_msgs/protobuf.hpp" // generated: user_msgs::registerProtobuf()
#endif
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
#include <lux/communication/codec/flatbuffers.hpp>
#include "user_msgs/flatbuffers.hpp" // generated: user_msgs::registerFlatbuffers()
#endif

// For the comparison with a built-in message's codec.
#include "lux/communication/builtin_msgs/sensor_msgs/imu.st.h"

namespace codec = lux::communication::codec;
using user_msgs::BatchS;
using user_msgs::EQuality;
using user_msgs::GridS;
using user_msgs::ReadingS;

namespace
{
    int failures = 0;
    int checks   = 0;

    void check(bool ok, const char* what)
    {
        ++checks;
        if (!ok)
        {
            ++failures;
            std::cout << "  FAILED: " << what << "\n";
        }
    }

    ReadingS reading(int n)
    {
        ReadingS r;
        r.timestamp = {1700000000ull + static_cast<uint64_t>(n), 123456789ull};
        r.sensor   = "sensor-" + std::to_string(n);
        r.value    = 0.5 + n;
        r.quality  = n % 2 ? EQuality::GOOD : EQuality::POOR;
        r.position = Eigen::Vector3d(1.5 * n, -2.5 * n, 3.5 * n);
        r.grid.rows = 2;
        r.grid.cols = static_cast<uint32_t>(n + 1);
        for (uint32_t i = 0; i < r.grid.rows * r.grid.cols; ++i)
            r.grid.cells.push_back(0.25f * static_cast<float>(i + 1) + static_cast<float>(n));
        for (int i = 0; i < 16; ++i)
            r.pose(i / 4, i % 4) = 100.0 * n + i + 0.5; // every cell its own value
        for (int i = 0; i < n; ++i)
            r.path.emplace_back(0.5 * i, n, -1.5 * i);
        r.corners = {Eigen::Vector3d(n, 1, 2), Eigen::Vector3d(-n, -1, -2)};
        r.cache = 77; // does not travel
        return r;
    }

    BatchS batch()
    {
        BatchS b;
        b.id    = 42;
        b.first = reading(1);
        for (int n = 2; n <= 4; ++n)
            b.readings.push_back(reading(n));
        b.ends = {reading(5), reading(6)};
        return b;
    }

    /// Equal in everything that is part of the message.
    bool same(const ReadingS& a, const ReadingS& b)
    {
        return a.timestamp.secs == b.timestamp.secs && a.timestamp.nsecs == b.timestamp.nsecs && a.sensor == b.sensor && a.value == b.value &&
               a.quality == b.quality && a.position == b.position && a.grid.rows == b.grid.rows &&
               a.grid.cols == b.grid.cols && a.grid.cells == b.grid.cells && a.pose == b.pose && a.path == b.path &&
               a.corners == b.corners;
    }
    bool same(const BatchS& a, const BatchS& b)
    {
        if (a.id != b.id || !same(a.first, b.first) || a.readings.size() != b.readings.size())
            return false;
        for (size_t i = 0; i < a.readings.size(); ++i)
            if (!same(a.readings[i], b.readings[i]))
                return false;
        return same(a.ends[0], b.ends[0]) && same(a.ends[1], b.ends[1]);
    }

    /// @p sample through @p c and back.
    bool roundTrip(const codec::Codec& c, const BatchS& sample)
    {
        const size_t size = c.measure(&sample);
        if (size == 0 || size == codec::kCannotEncode)
            return false;
        std::vector<uint64_t> wire(size / 8 + 1);
        if (!c.write(&sample, wire.data(), size))
            return false;
        BatchS back;
        back.first.cache = 5;
        if (!c.read(&back, wire.data(), size) || !same(sample, back))
            return false;
        // What is no field of the message was not sent.
        if (back.first.cache == 77 || (!back.readings.empty() && back.readings[0].cache == 77))
            return false;
        // And half a message is not one.
        BatchS half;
        return !c.read(&half, wire.data(), size / 2) || !same(sample, half);
    }

    template <typename ST>
    std::vector<codec::Codec> codecsOf(std::string_view message)
    {
        return codec::boundCodecs<ST>(message);
    }
}

int main()
{
    std::cout << "Messages of a project of its own\n";
    const BatchS sample = batch();

    // ── What is generated for the structs themselves (reading.meta.h) ──
    {
        check(lux_message_name(static_cast<const ReadingS*>(nullptr)) == "user_msgs.Reading", "a struct has its message's name");
        check(lux_message_name(static_cast<const BatchS*>(nullptr)) == "user_msgs.Batch", "each of them");

        // With a string and vectors in them they are written field by field.
        const size_t size = lux_serialized_size(sample);
        std::vector<char> wire(size);
        check(size > 100 && lux_serialize(sample, wire.data(), size) == size, "a struct is written as its own bytes");
        BatchS back;
        check(lux_deserialize(back, wire.data(), size) && same(sample, back), "and read back");
        BatchS cut;
        check(!lux_deserialize(cut, wire.data(), size - 3), "not from bytes cut short");
        check(lux_serialize_fingerprint(static_cast<const BatchS*>(nullptr)) !=
                  lux_serialize_fingerprint(static_cast<const ReadingS*>(nullptr)),
              "the form of those bytes has a fingerprint per struct");
    }

    // ── The formats ──
    check(codec::registeredFormats().empty(), "no format is known before one is registered");
    check(codecsOf<BatchS>("user_msgs.Batch").empty(), "and the messages have no codec of any");

    std::vector<codec::Format> expected;
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
    {
        user_msgs::registerFlatbuffers();
        user_msgs::registerFlatbuffers(); // again: nothing changes
        expected.push_back(codec::kFlatbuffers);
        check(codec::formatName(codec::kFlatbuffers) == "flatbuffers", "the generated function registers flatbuffers");
        check(codecsOf<lux::communication::builtin_msgs::sensor_msgs::ImuS>("lux.communication.builtin_msgs.sensor_msgs.Imu").size() == 1,
              "with the built-in messages");

        const auto batch_codecs   = codecsOf<BatchS>("user_msgs.Batch");
        const auto reading_codecs = codecsOf<ReadingS>("user_msgs.Reading");
        check(batch_codecs.size() == 1 && reading_codecs.size() == 1, "and gives this project's messages their codecs");
        if (batch_codecs.size() == 1 && reading_codecs.size() == 1)
        {
            check(batch_codecs[0].id.format() == codec::kFlatbuffers && batch_codecs[0].id.fingerprint() != 0,
                  "flatbuffers: with the fingerprint of the schema");
            // Both structs are in one header, so in one schema file.
            check(batch_codecs[0].id == reading_codecs[0].id, "flatbuffers: one schema file, one fingerprint");
            check(roundTrip(batch_codecs[0], sample), "flatbuffers: a message goes through and comes back");
        }
    }
#endif
#ifdef LUX_HAVE_CODEC_PROTOBUF
    {
        user_msgs::registerProtobuf();
        user_msgs::registerProtobuf();
        expected.push_back(codec::kProtobuf);
        check(codec::formatName(codec::kProtobuf) == "protobuf", "the generated function registers protobuf");
        check(!codecsOf<lux::communication::builtin_msgs::sensor_msgs::ImuS>("lux.communication.builtin_msgs.sensor_msgs.Imu").empty(),
              "with the built-in messages");

        codec::Codec found{};
        for (const codec::Codec& c : codecsOf<BatchS>("user_msgs.Batch"))
            if (c.id.format() == codec::kProtobuf)
                found = c;
        check(static_cast<bool>(found.id), "and gives this project's messages their codecs");
        if (found.id)
        {
            check(found.id.fingerprint() == 0, "protobuf: no fingerprint");
            check(roundTrip(found, sample), "protobuf: a message goes through and comes back");
        }
    }
#endif

    // ── Together ──
    {
        check(codec::registeredFormats() == expected, "the formats stand in the order they were registered in");
        const auto all = codecsOf<BatchS>("user_msgs.Batch");
        check(all.size() == expected.size(), "a message has one codec of each");
        for (size_t i = 0; i < all.size() && i < expected.size(); ++i)
            check(all[i].id.format() == expected[i], "in that order");
        // A struct of another type under the same name has none of them.
        check(codecsOf<ReadingS>("user_msgs.Batch").empty(), "a codec belongs to one struct");
    }

    std::cout << checks << " checks, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
