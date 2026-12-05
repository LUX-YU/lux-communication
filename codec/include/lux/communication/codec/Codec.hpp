#pragma once
/// Codec — what turns a message into bytes for another process, and back.
///
/// A message type has zero or more of these.  An endpoint offers them to the
/// endpoints of its topic in other processes, and uses with each the one
/// they both have (choose(), below).
///
/// This library is the interface only: what a codec is, how two endpoints
/// settle on one, and the table a program fills at run time (Registry.hpp).
/// The wire formats themselves are implementations of it, each a library of
/// its own that a program links and registers when it wants that format — so
/// that what carries the messages (node) needs this interface and none of
/// the formats.
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include <lux/communication/codec/visibility.h>

namespace lux::communication::codec
{
    /// The family an encoding belongs to.  The values travel in discovery and
    /// in every message, so they are fixed.
    ///
    /// Named here are the two a type can bring with it (Native, Custom).
    /// Every other format is an implementation that names its own value and
    /// is registered at run time (registerFormat): the rest of 2 to 63 is
    /// kept for the implementations that come with this library (protobuf 2,
    /// flatbuffers 3), 64 and up are free for your own.
    enum class Format : uint8_t
    {
        None   = 0,
        Native = 1, ///< the message's bytes as they lie in memory
        Custom = 4, ///< the type's own lux_serialize / lux_deserialize
        User   = 64,
    };

    /// A type's own bytes (Native, Custom), as opposed to a format registered
    /// to be portable.
    constexpr bool isOwnBytes(Format format) noexcept
    {
        return format == Format::Native || format == Format::Custom;
    }

    /// What the format is called in reports: the name it was registered
    /// under, "format <n>" for one that was not.
    LUX_CODEC_PUBLIC std::string formatName(Format format);

    /// One way of writing one message: its format, and a fingerprint that
    /// tells apart what two builds of that format cannot read from each other
    /// (the layout of the struct, the schema).  Two endpoints use an encoding
    /// between them only when their ids are equal.
    ///
    /// Packed into 64 bits — format on top, 56 bits of fingerprint below —
    /// because that is how it is announced and how it travels in every frame.
    class EncodingId
    {
    public:
        constexpr EncodingId() = default;
        constexpr EncodingId(Format format, uint64_t fingerprint)
            : value_((static_cast<uint64_t>(format) << 56) | (fingerprint & kFingerprintMask))
        {
        }

        static constexpr EncodingId fromValue(uint64_t value)
        {
            EncodingId id;
            id.value_ = value;
            return id;
        }

        constexpr uint64_t value() const { return value_; }
        constexpr Format format() const { return static_cast<Format>(value_ >> 56); }
        constexpr uint64_t fingerprint() const { return value_ & kFingerprintMask; }

        /// False for "no encoding".
        constexpr explicit operator bool() const { return format() != Format::None; }

        friend constexpr bool operator==(EncodingId, EncodingId) = default;

    private:
        static constexpr uint64_t kFingerprintMask = (uint64_t{1} << 56) - 1;
        uint64_t value_ = 0;
    };

    /// "native#1a2b3c", or the registered name of the format — for reports.
    LUX_CODEC_PUBLIC std::string describe(EncodingId id);

    /// What Codec::measure returns for a message that cannot be written.
    inline constexpr size_t kCannotEncode = std::numeric_limits<size_t>::max();

    /// One encoding of one C++ type: three plain functions.
    ///
    /// The message is passed as a pointer to that type (the functions cast it
    /// back); nothing here depends on the type, so a codec can be handed
    /// through code that does not know it.
    ///
    /// Sending goes in two steps because some formats only know the size once
    /// the message has been built: measure() says how many bytes the message
    /// takes — and may prepare them in memory the codec keeps per thread —
    /// then write() puts exactly that many at the destination.  write() may
    /// be called several times after one measure() (once per receiver), always
    /// on the same thread, for the same message, and before that thread
    /// measures another message with a codec of the same format.
    struct Codec
    {
        EncodingId id;

        /// The size of @p msg in this encoding, or kCannotEncode.
        size_t (*measure)(const void* msg) = nullptr;

        /// Write @p msg to @p dst, which has room for the @p size bytes
        /// measure() returned.  False when the message cannot be written.
        bool (*write)(const void* msg, void* dst, size_t size) = nullptr;

        /// Fill @p msg (a default-constructed object — or, for the Native and
        /// Custom formats of a type whose reading sets the whole of a used
        /// object, message::native::ReadsIntoUsed, one that held another
        /// message) from @p size bytes.
        /// The bytes come from another process or machine: nothing in them
        /// is to be trusted, and nothing outside them read.  False when they
        /// are not a message.
        bool (*read)(void* msg, const void* bytes, size_t size) = nullptr;

        /// The encoding is the object's own bytes: memory that holds the
        /// message already holds its wire form.  (What lets a loaned message
        /// reach other processes without a copy.)
        bool in_place = false;
    };

    /// Adapters from functions that take the message by its type:
    ///
    ///     Codec{id, &Typed<Imu>::measure<&imuSize>, &Typed<Imu>::write<&imuWrite>, &Typed<Imu>::read<&imuRead>}
    ///
    /// with  size_t imuSize(const Imu&);  bool imuWrite(const Imu&, void*, size_t);
    ///       bool imuRead(Imu&, const void*, size_t);
    template <typename T>
    struct Typed
    {
        template <auto Fn>
        static size_t measure(const void* msg) { return Fn(*static_cast<const T*>(msg)); }

        template <auto Fn>
        static bool write(const void* msg, void* dst, size_t size) { return Fn(*static_cast<const T*>(msg), dst, size); }

        template <auto Fn>
        static bool read(void* msg, const void* bytes, size_t size) { return Fn(*static_cast<T*>(msg), bytes, size); }
    };

    /// The most encodings one endpoint announces.
    inline constexpr size_t kMaxEncodings = 4;

    /// Which encoding a publisher and a subscriber of one topic use between
    /// them: the first one in the publisher's order that the subscriber has
    /// as well; none when they share none.
    ///
    /// The publisher's order, because the publisher is the one that pays for
    /// encoding: its subscribers then end up on one encoding whenever they
    /// can, and a message is encoded once.  That order is the order of its
    /// list, except for the encodings that are a type's own bytes (Native,
    /// Custom): between two processes of one machine (@p same_machine) they
    /// come first — nothing is cheaper — and between machines last, behind
    /// every format that was registered in order to be portable.
    ///
    /// Both ends work this out for themselves from what the other announced,
    /// and arrive at the same answer.
    LUX_CODEC_PUBLIC EncodingId choose(
        std::span<const uint64_t> publisher,
        std::span<const uint64_t> subscriber,
        bool same_machine
    );

    /// "native#1a2b3c, <format>" — a list of encodings as announced, for reports.
    LUX_CODEC_PUBLIC std::string describe(std::span<const uint64_t> encodings);
} // namespace lux::communication::codec
