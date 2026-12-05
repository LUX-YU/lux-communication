#pragma once
/// What a message type says of itself about crossing a process boundary —
/// the functions the libraries that carry messages look for, by ADL, next
/// to the type:
///
///     uint64_t lux_native_fingerprint(const T*);
///         "my bytes are the message": the type is copied as it lies, and two
///         processes exchange it only when their fingerprints are equal.  It
///         has to change with everything that changes what the bytes mean:
///         the fields, their types and offsets, the size.
///
///     size_t lux_serialized_size(const T&);
///     size_t lux_serialize  (const T&, void* buf, size_t max);   // bytes written, 0 on failure
///     bool   lux_deserialize(T&, const void* buf, size_t len);
///         "I write myself": an encoding of the type's own.  Optionally
///     uint64_t lux_serialize_fingerprint(const T*);
///         when two builds of the type may not read each other's bytes.
///
/// A struct marked as a message (msg_meta.hpp) gets one set or the other
/// from the *.meta.h generated for it (native.hpp); a type may also write
/// them by hand.  Every translation unit that sees the type must see them.
///
/// One definition of these, for whoever carries messages: the node library
/// (detail/Codecs.hpp) and the generic writing of structs (native.hpp).

#include <concepts>
#include <cstddef>
#include <cstdint>

namespace lux::communication::message
{
    /// FNV-1a over 64-bit numbers: what every fingerprint here is made with.
    inline constexpr uint64_t kFnvOffset = 14695981039346656037ull;
    constexpr uint64_t fnvMix(uint64_t hash, uint64_t value)
    {
        return (hash ^ value) * 1099511628211ull; // one round
    }

    /// A type that says its bytes are the message (lux_native_fingerprint).
    template <typename T>
    concept DeclaredBitwise = requires {
        { lux_native_fingerprint(static_cast<const T*>(nullptr)) } -> std::convertible_to<uint64_t>;
    };

    /// A type that writes itself (lux_serialized_size / lux_serialize / lux_deserialize).
    template <typename T>
    concept OwnBytes = requires(const T& c, T& m, void* dst, const void* src, size_t n) {
        { lux_serialized_size(c) } -> std::convertible_to<size_t>;
        { lux_serialize(c, dst, n) } -> std::convertible_to<size_t>;
        { lux_deserialize(m, src, n) } -> std::same_as<bool>;
    };

    /// ... and says its lux_deserialize sets the whole of a value that held
    /// another message before (lux_deserialize_reuses), so that a receiver
    /// may read into a used value and keep its buffers:
    ///
    ///     constexpr bool lux_deserialize_reuses(const MyType*) { return true; }
    template <typename T>
    concept DeserializesIntoUsed = OwnBytes<T> && requires {
        { lux_deserialize_reuses(static_cast<const T*>(nullptr)) } -> std::convertible_to<bool>;
    } && lux_deserialize_reuses(static_cast<const T*>(nullptr));

    /// ... and says which build of it wrote the bytes (lux_serialize_fingerprint).
    template <typename T>
    concept HasOwnFingerprint = requires {
        { lux_serialize_fingerprint(static_cast<const T*>(nullptr)) } -> std::convertible_to<uint64_t>;
    };
} // namespace lux::communication::message
