// The built-in message structs as their own bytes (native.hpp): what the
// communication library uses between the processes of one machine.
//
//   1. which structs are copied as they lie, and which are written field by
//      field — decided by the compiler from the members, checked here;
//   2. names and fingerprints;
//   3. every message through write and read, back unchanged;
//   4. bytes that are not a message — cut short, too long, with a length
//      that cannot be — are refused, and nothing outside them is read.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "lux/communication/message/native.hpp"
#include "lux/communication/message/native_eigen.hpp"

#include "samples.hpp"

using namespace test_samples;
namespace native = lux::communication::message::native;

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

    // ── 1. What the compiler makes of the structs ──

    template <typename T>
    concept CopiedAsItLies = requires { lux_native_fingerprint(static_cast<const T*>(nullptr)); };
    template <typename T>
    concept WrittenFieldByField = requires(const T& c, T& m, void* dst, const void* src, size_t n) {
        lux_serialized_size(c);
        lux_serialize(c, dst, n);
        lux_deserialize(m, src, n);
    };

    // Fixed-size members only: the struct's bytes are the message.
    static_assert(CopiedAsItLies<cm::TimestampS> && !WrittenFieldByField<cm::TimestampS>);
    static_assert(CopiedAsItLies<gm::AccelS>);
    static_assert(CopiedAsItLies<gm::TwistS>);
    static_assert(CopiedAsItLies<gm::PoseS>);
    static_assert(CopiedAsItLies<gm::PoseStampedS>);
    static_assert(CopiedAsItLies<gm::TransformS>);
    static_assert(CopiedAsItLies<gm::TransformStampedS>);
    static_assert(CopiedAsItLies<sm::CameraParametersS>);
    static_assert(CopiedAsItLies<sm::ImuS> && !WrittenFieldByField<sm::ImuS>);
    static_assert(CopiedAsItLies<sm::ImuStampedS>);
    static_assert(CopiedAsItLies<sm::ImuParametersS>);
    static_assert(CopiedAsItLies<sm::NavsatS>);
    static_assert(CopiedAsItLies<sm::NavsatStampedS>);
    // An image holds a pointer: its bytes are not the message.
    static_assert(WrittenFieldByField<sm::ImageS> && !CopiedAsItLies<sm::ImageS>);
    static_assert(WrittenFieldByField<sm::ImageStampedS> && !CopiedAsItLies<sm::ImageStampedS>);
    static_assert(WrittenFieldByField<sm::ImageGroupStampedS> && !CopiedAsItLies<sm::ImageGroupStampedS>);
    static_assert(WrittenFieldByField<sm::ImagePairStampedS> && !CopiedAsItLies<sm::ImagePairStampedS>);

    static_assert(native::Bitwise<Eigen::Vector3d> && native::Bitwise<Eigen::Quaterniond> && native::Bitwise<Eigen::Matrix3d>);
    static_assert(!native::Bitwise<Eigen::VectorXd> && !native::Bitwise<Eigen::MatrixXd>);
    static_assert(!native::Bitwise<std::string> && !native::Bitwise<std::vector<double>>);

    // Reading sets the whole of a used value: a receiver may read into one
    // again (and keep its buffers).
    static_assert(native::ReadsIntoUsed<sm::ImageS>, "an image says so (lux_deserialize_reuses)");
    static_assert(native::ReadsIntoUsed<sm::ImageStampedS> && native::ReadsIntoUsed<sm::ImageGroupStampedS> &&
                  native::ReadsIntoUsed<sm::ImagePairStampedS>);
    static_assert(native::ReadsIntoUsed<gm::PoseStampedS> && native::ReadsIntoUsed<sm::ImuStampedS>);
    static_assert(native::ReadsIntoUsed<std::vector<std::string>> && native::ReadsIntoUsed<Eigen::MatrixXd>);

    // A type that writes itself and does not say so is read into a fresh value.
    struct SaysNothing
    {
        int value = 0;
    };
    size_t lux_serialized_size(const SaysNothing&) { return sizeof(int); }
    size_t lux_serialize(const SaysNothing& m, void* dst, size_t) { std::memcpy(dst, &m.value, sizeof(int)); return sizeof(int); }
    bool   lux_deserialize(SaysNothing& m, const void* src, size_t) { std::memcpy(&m.value, src, sizeof(int)); return true; }
    static_assert(lux::communication::message::OwnBytes<SaysNothing> && !native::ReadsIntoUsed<SaysNothing>);
    static_assert(!native::ReadsIntoUsed<std::vector<SaysNothing>>);

} // namespace

// ── A struct with every kind of dynamic member, described by hand ──
//
// (No built-in message has a string or a matrix of any size yet; the code
// that writes them is there for the ones that will.)
namespace native_test_types
{
    struct Everything
    {
        int32_t              id = 0;
        std::string          label;
        std::vector<double>  samples;
        Eigen::VectorXd      vector;
        Eigen::MatrixXd      matrix;
        std::vector<sm::ImageS> images;
        gm::PoseS            pose;
    };

    template <typename Visitor, typename Message>
        requires std::same_as<std::remove_const_t<Message>, Everything>
    void lux_visit_fields(Visitor&& visit, Message& msg)
    {
        visit("id", msg.id);
        visit("label", msg.label);
        visit("samples", msg.samples);
        visit("vector", msg.vector);
        visit("matrix", msg.matrix);
        visit("images", msg.images);
        visit("pose", msg.pose);
    }
    auto lux_field_types(const Everything*)
        -> native::Fields<int32_t, std::string, std::vector<double>, Eigen::VectorXd, Eigen::MatrixXd,
                          std::vector<sm::ImageS>, gm::PoseS>;
    LUX_MESSAGE_NATIVE_HOOKS(Everything)

    /// An item far larger than the least it takes on the wire would be
    /// were each counted as one byte: 64 KiB of numbers and a name.
    struct Big
    {
        std::array<double, 8192> values{};
        std::string              name;
    };
    template <typename Visitor, typename Message>
        requires std::same_as<std::remove_const_t<Message>, Big>
    void lux_visit_fields(Visitor&& visit, Message& msg)
    {
        visit("values", msg.values);
        visit("name", msg.name);
    }
    auto lux_field_types(const Big*) -> native::Fields<std::array<double, 8192>, std::string>;
    LUX_MESSAGE_NATIVE_HOOKS(Big)

    struct Bigs
    {
        std::vector<Big> items;
    };
    template <typename Visitor, typename Message>
        requires std::same_as<std::remove_const_t<Message>, Bigs>
    void lux_visit_fields(Visitor&& visit, Message& msg)
    {
        visit("items", msg.items);
    }
    auto lux_field_types(const Bigs*) -> native::Fields<std::vector<Big>>;
    LUX_MESSAGE_NATIVE_HOOKS(Bigs)
} // namespace native_test_types

namespace
{
    using native_test_types::Everything;

    static_assert(WrittenFieldByField<Everything> && !CopiedAsItLies<Everything>);

    Everything sampleEverything()
    {
        Everything e;
        e.id = 42;
        e.label = "a label";
        e.samples = {1.5, -2.5, 3.5};
        e.vector = Eigen::VectorXd(4);
        e.vector << 1, -2, 3, -4;
        e.matrix = Eigen::MatrixXd(2, 3);
        e.matrix << 1.5, -2.5, 3.5, -4.5, 5.5, -6.5;
        e.images.push_back(sampleImage(1));
        e.images.push_back(sm::ImageS()); // one without pixels
        e.images.push_back(sampleImage(2, 2));
        e.pose = samplePose();
        return e;
    }

    // ── 3. Through write and read ──

    /// The message as the communication library would send it.
    template <typename T>
    std::vector<char> written(const T& msg)
    {
        std::vector<char> bytes;
        if constexpr (CopiedAsItLies<T>)
        {
            bytes.resize(sizeof(T));
            std::memcpy(bytes.data(), static_cast<const void*>(&msg), sizeof(T));
        }
        else
        {
            bytes.resize(lux_serialized_size(msg));
            const size_t n = lux_serialize(msg, bytes.data(), bytes.size());
            check(n == bytes.size(), "writes as many bytes as it said it would");
        }
        return bytes;
    }

    template <typename T>
    bool readInto(T& msg, const char* bytes, size_t size)
    {
        if constexpr (CopiedAsItLies<T>)
        {
            if (size != sizeof(T))
                return false;
            std::memcpy(static_cast<void*>(&msg), bytes, sizeof(T));
            return true;
        }
        else
        {
            // From a buffer of exactly that size: reading a byte beyond it
            // is something a sanitizer sees.
            std::vector<char> exact(bytes, bytes + size);
            return lux_deserialize(msg, exact.data(), exact.size());
        }
    }

    template <typename T>
    void roundTrip(const char* name, const T& sample)
    {
        const std::vector<char> bytes = written(sample);
        T back{};
        check(readInto(back, bytes.data(), bytes.size()), std::string(name) + ": reads");
        check(same(sample, back), std::string(name) + ": comes back unchanged");

        // Into an object that already held something else.
        T again = sample;
        check(readInto(again, bytes.data(), bytes.size()) && same(sample, again),
              std::string(name) + ": read over an object in use");
    }

    // ── 4. Bytes that are not a message ──

    template <typename T>
    void refusesDamage(const char* name, const T& sample)
    {
        const std::vector<char> bytes = written(sample);

        // Cut short anywhere: never a message, never a read past the end.
        int accepted = 0;
        for (size_t size = 0; size < bytes.size(); ++size)
        {
            T out{};
            if (readInto(out, bytes.data(), size))
                ++accepted;
        }
        check(accepted == 0, std::string(name) + ": refused when cut short (" + std::to_string(accepted) +
                                 " of " + std::to_string(bytes.size()) + " lengths accepted)");

        // Longer than the message.
        std::vector<char> longer = bytes;
        longer.push_back(0);
        T out{};
        check(!readInto(out, longer.data(), longer.size()), std::string(name) + ": refused with a byte too many");
    }
}

int main()
{
    // ── Names: the same in every build and format ──
    check(lux_message_name(static_cast<const sm::ImuS*>(nullptr)) == "lux.communication.builtin_msgs.sensor_msgs.Imu",
          "Imu is named after its message");
    check(lux_message_name(static_cast<const cm::TimestampS*>(nullptr)) == "lux.communication.builtin_msgs.common_msgs.Timestamp",
          "Timestamp is named after its message");
    check(lux_message_name(static_cast<const sm::ImageS*>(nullptr)) == "lux.communication.builtin_msgs.sensor_msgs.Image",
          "Image is named after its message");
    check(lux_message_name(static_cast<const sm::ImagePairStampedS*>(nullptr)) ==
              "lux.communication.builtin_msgs.sensor_msgs.ImagePairStamped",
          "a stamped pair of images is a message of its own");

    // ── Fingerprints ──
    check(native::fingerprint<sm::ImuS>() == native::fingerprint<sm::ImuS>(), "a fingerprint is stable");
    check(native::fingerprint<sm::ImuS>() != native::fingerprint<sm::NavsatS>(), "different structs differ");
    check(native::fingerprint<sm::ImuS>() != native::fingerprint<sm::ImuStampedS>(), "a struct and what contains it differ");
    check(native::fingerprint<sm::ImageGroupStampedS>() != native::fingerprint<sm::ImagePairStampedS>(),
          "a group of images and a pair are written differently");
    check(lux_native_fingerprint(static_cast<const sm::ImuS*>(nullptr)) == native::fingerprint<sm::ImuS>(),
          "the hook gives the struct's fingerprint");
    check(lux_serialize_fingerprint(static_cast<const sm::ImageStampedS*>(nullptr)) == native::fingerprint<sm::ImageStampedS>(),
          "also for a struct written field by field");

    // ── Fingerprints: the values themselves ──
    // What two processes compare before they exchange a message as written
    // here.  They change when a struct changes — then the line is updated,
    // knowingly — and must not change when only this library's code does.
    // (Pinned for the layout every build we make has: 64-bit, little endian,
    // Eigen aligning to 16 bytes.  LUX_PRINT_FINGERPRINTS=1 prints them.)
    {
        struct Pin
        {
            const char* type;
            uint64_t    now;
            uint64_t    pinned;
        };
        const Pin pins[] = {
            {"cm::TimestampS", native::fingerprint<cm::TimestampS>(), 0x6dcd8efc239ffc1eull},
            {"gm::PoseS", native::fingerprint<gm::PoseS>(), 0x98c5600982cb4bb9ull},
            {"gm::PoseStampedS", native::fingerprint<gm::PoseStampedS>(), 0x0cc022b591195eeeull},
            {"gm::TwistS", native::fingerprint<gm::TwistS>(), 0x0da2a574ef92b341ull},
            {"sm::ImuS", native::fingerprint<sm::ImuS>(), 0x25f1b25df433665aull},
            {"sm::ImuStampedS", native::fingerprint<sm::ImuStampedS>(), 0x82109b261dadcaa1ull},
            {"sm::NavsatS", native::fingerprint<sm::NavsatS>(), 0xd74e559ec539bd84ull},
            {"sm::CameraParametersS", native::fingerprint<sm::CameraParametersS>(), 0x6a6a60bdcb4abfa2ull},
            {"sm::ImageStampedS", native::fingerprint<sm::ImageStampedS>(), 0x15c65e769fdd9e5dull},
            {"sm::ImagePairStampedS", native::fingerprint<sm::ImagePairStampedS>(), 0x15b698caae9e91adull},
            {"sm::ImageGroupStampedS", native::fingerprint<sm::ImageGroupStampedS>(), 0x228f4135b33b2db4ull},
        };
        const bool print = std::getenv("LUX_PRINT_FINGERPRINTS") != nullptr;
        const bool usual_layout = sizeof(void*) == 8 && alignof(Eigen::Matrix4d) == 16;
        for (const Pin& p : pins)
        {
            if (print)
                std::printf("PIN %s 0x%016llx\n", p.type, static_cast<unsigned long long>(p.now));
            if (usual_layout)
                check(p.now == p.pinned, std::string("the fingerprint of ") + p.type + " is the pinned one");
        }
    }

    // ── Sizes: what is written is what there is ──
    check(sizeof(cm::TimestampS) == 16, "a timestamp is two 64-bit numbers");
    {
        const sm::ImageS image = sampleImage(1);
        check(lux_serialized_size(image) == 16 + 36, "an image: its shape, then its pixels");
        check(lux_serialized_size(sm::ImageS()) == 16, "an image without pixels: its shape");
        const sm::ImageStampedS stamped{sampleTimestamp(), sampleImage(1)};
        // timestamp, the image's length, the image
        check(lux_serialized_size(stamped) == 16 + 8 + 16 + 36, "a stamped image adds the timestamp and a length");
    }

    // ── Round trips ──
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
    roundTrip("Image", sampleImage(1));
    roundTrip("Image (16-bit)", sampleImage(2, 2));
    roundTrip("Image (no pixels)", sm::ImageS());
    roundTrip<sm::ImageStampedS>("ImageStamped", {sampleTimestamp(), sampleImage(7, 2)});
    roundTrip("ImageGroupStamped", sampleImageGroup());
    roundTrip<sm::ImageGroupStampedS>("ImageGroupStamped (no images)", {sampleTimestamp(), {}});
    roundTrip("ImagePairStamped", sampleImagePair());
    roundTrip("Everything", sampleEverything());

    // Read over a message of the same shapes: the pixel buffers are kept.
    {
        sm::ImageGroupStampedS group = sampleImageGroup();
        sm::ImageGroupStampedS next;
        next.timestamp = sampleTimestamp();
        next.images.push_back(sampleImage(11));
        next.images.push_back(sampleImage(21, 2));
        const void* first = group.images[0].data();
        const void* second = group.images[1].data();
        const auto bytes = written(next);
        check(readInto(group, bytes.data(), bytes.size()) && same(group, next),
              "ImageGroupStamped read over another: the new content");
        check(group.images[0].data() == first && group.images[1].data() == second,
              "ImageGroupStamped read over one of the same shapes: the pixel buffers are kept");
    }

    // A member that is no field of the message travels all the same when
    // the struct is copied as it lies.
    {
        const sm::CameraParametersS camera = sampleCamera();
        const auto bytes = written(camera);
        sm::CameraParametersS back{};
        readInto(back, bytes.data(), bytes.size());
        check(back.resolution == camera.resolution, "CameraParameters: the resolution comes along");
    }

    // ── Damage ──
    refusesDamage("Image", sampleImage(1));
    refusesDamage<sm::ImageStampedS>("ImageStamped", {sampleTimestamp(), sampleImage(7, 2)});
    refusesDamage("ImageGroupStamped", sampleImageGroup());
    refusesDamage("ImagePairStamped", sampleImagePair());
    refusesDamage("Everything", sampleEverything());

    // A shape and pixels that disagree.
    {
        std::vector<char> bytes = written(sampleImage(1));
        int32_t wider = 5;
        std::memcpy(bytes.data(), &wider, sizeof(wider)); // width: 4 -> 5
        sm::ImageS image = sampleImage(3);
        check(!readInto(image, bytes.data(), bytes.size()) && isEmpty(image),
              "Image whose pixels are not what its shape calls for: refused, and empty");

        int32_t negative = -4;
        std::memcpy(bytes.data(), &negative, sizeof(negative));
        check(!readInto(image, bytes.data(), bytes.size()), "Image with a negative width: refused");

        const int32_t huge[4] = {0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff};
        std::memcpy(bytes.data(), huge, sizeof(huge));
        check(!readInto(image, bytes.data(), bytes.size()), "Image whose size overflows: refused");
    }
    // Lengths that cannot be.
    {
        // The count of images of a group, set beyond anything the bytes could hold.
        std::vector<char> bytes = written(sampleImageGroup());
        const uint64_t absurd = ~uint64_t{0} / 2;
        std::memcpy(bytes.data() + sizeof(cm::TimestampS), &absurd, sizeof(absurd));
        sm::ImageGroupStampedS group;
        check(!readInto(group, bytes.data(), bytes.size()), "a count beyond the message: refused");
    }
    {
        // Everything: id, then the label's length.
        std::vector<char> bytes = written(sampleEverything());
        const uint64_t absurd = bytes.size();
        std::memcpy(bytes.data() + sizeof(int32_t), &absurd, sizeof(absurd));
        Everything out;
        check(!readInto(out, bytes.data(), bytes.size()), "a string longer than the message: refused");
    }
    {
        // A matrix whose rows x cols overflows, and a vector with two columns.
        Everything e;
        e.matrix = Eigen::MatrixXd(1, 1);
        e.matrix << 1.0;
        std::vector<char> bytes = written(e);
        // id(4) label(8) samples(8) vector(rows 8, cols 8) matrix(rows 8, cols 8, 1 value)
        const size_t vector_cols = 4 + 8 + 8 + 8;
        const size_t matrix_rows = vector_cols + 8;
        const uint64_t top = uint64_t{1} << 62;
        std::vector<char> overflow = bytes;
        std::memcpy(overflow.data() + matrix_rows, &top, sizeof(top));
        std::memcpy(overflow.data() + matrix_rows + 8, &top, sizeof(top));
        Everything out;
        check(!readInto(out, overflow.data(), overflow.size()), "a matrix whose size overflows: refused");

        const uint64_t two = 2;
        std::vector<char> two_columns = bytes;
        std::memcpy(two_columns.data() + vector_cols, &two, sizeof(two));
        check(!readInto(out, two_columns.data(), two_columns.size()), "a column vector with two columns: refused");
    }
    {
        // A matrix without rows and with 2^63 columns: no values to read,
        // but no Eigen::Index holds the count (it would be negative).
        Everything e;
        e.matrix = Eigen::MatrixXd(0, 2);
        std::vector<char> bytes = written(e);
        const size_t matrix_cols = 4 + 8 + 8 + 8 + 8 + 8;
        const uint64_t huge = uint64_t{1} << 63;
        std::memcpy(bytes.data() + matrix_cols, &huge, sizeof(huge));
        Everything out;
        check(!readInto(out, bytes.data(), bytes.size()) && out.matrix.cols() >= 0,
              "a matrix of 0 x 2^63: refused");
    }
    {
        // A count of items each 64 KiB in memory, as many as there are
        // bytes left: refused before room is made for them.
        std::vector<char> bytes(sizeof(uint64_t) + (size_t{1} << 20), 0);
        const uint64_t n = size_t{1} << 20;
        std::memcpy(bytes.data(), &n, sizeof(n));
        native_test_types::Bigs out;
        bool refused = false, threw = false;
        try
        {
            refused = !readInto(out, bytes.data(), bytes.size());
        }
        catch (const std::bad_alloc&)
        {
            threw = true;
        }
        check(refused && !threw && out.items.capacity() < 1024,
              "a count of large items beyond what the bytes could hold: refused before reserving (" +
                  std::string(threw ? "threw bad_alloc" : "capacity " + std::to_string(out.items.capacity())) + ")");
    }
    // A buffer too small to write into.
    {
        const sm::ImageS image = sampleImage(1);
        std::vector<char> small(lux_serialized_size(image) - 1);
        check(lux_serialize(image, small.data(), small.size()) == 0, "an image is not written into too small a buffer");
        const sm::ImageStampedS stamped{sampleTimestamp(), sampleImage(1)};
        std::vector<char> small2(lux_serialized_size(stamped) - 1);
        check(lux_serialize(stamped, small2.data(), small2.size()) == 0, "nor a stamped one");
    }
    // A copy of an image without pixels has none either.
    {
        const sm::ImageS empty;
        const sm::ImageS copy(empty);
        sm::ImageS       assigned = sampleImage(1);
        assigned = empty;
        check(isEmpty(copy) && isEmpty(assigned), "a copy of an empty image is empty");
    }

    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
