#pragma once
/// The encodings a message type can cross a process boundary in.
///
/// Within a process a message is handed over as the object it is.  To reach
/// another process it has to become bytes, and both ends must agree how.
///
/// A type brings at most one with it — nothing to do, nothing to link:
///
///   its own bytes        a TriviallyCopyableMessage, or a type that declares
///                        lux_native_fingerprint()            → Format::Native
///   its own functions    lux_serialize / lux_deserialize /
///                        lux_serialized_size, found by ADL    → Format::Custom
///
/// (The functions, and the concepts that find them, are the component
/// message's: message/hooks.hpp.  A struct marked as a message gets them
/// generated.)
///
/// Every other encoding belongs to a wire format the program has registered
/// (codec/Registry.hpp): this library asks the table for the codecs of a
/// message and knows none of the formats.  An endpoint offers all of them;
/// which one a publisher and a subscriber use between them is settled when
/// they meet (codec::choose), and when they share none they do not connect.
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include <lux/communication/MessageTraits.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/codec/Registry.hpp>
#include <lux/communication/message/hooks.hpp>

namespace lux::communication::detail
{
    // What a type says of itself (message/hooks.hpp):
    //
    //   message::DeclaredBitwise   not trivially copyable as the language
    //                              defines it, and its bytes are the message
    //                              all the same (a struct of fixed-size Eigen
    //                              vectors, say): lux_native_fingerprint()
    //   message::OwnBytes          an encoding of its own: lux_serialized_size /
    //                              lux_serialize / lux_deserialize

    /// What a type that says nothing more is known by: how large it is,
    /// how it is aligned, and which way round its bytes are.
    template <typename T>
    constexpr uint64_t plainLayoutFingerprint()
    {
        uint64_t hash = message::kFnvOffset;
        hash = message::fnvMix(hash, sizeof(T));
        hash = message::fnvMix(hash, alignof(T));
        hash = message::fnvMix(hash, std::endian::native == std::endian::little ? 1 : 2);
        return hash;
    }

    template <typename T>
    codec::Codec nativeCodec()
    {
        uint64_t fingerprint;
        if constexpr (message::DeclaredBitwise<T>)
            fingerprint = lux_native_fingerprint(static_cast<const T*>(nullptr));
        else
            fingerprint = plainLayoutFingerprint<T>();

        codec::Codec c;
        c.id = codec::EncodingId(codec::Format::Native, fingerprint);
        c.measure = [](const void*) -> size_t { return sizeof(T); };
        c.write = [](const void* msg, void* dst, size_t size) -> bool
        {
            if (size != sizeof(T))
                return false;
            std::memcpy(dst, msg, sizeof(T));
            return true;
        };
        c.read = [](void* msg, const void* bytes, size_t size) -> bool
        {
            if (size != sizeof(T))
                return false;
            std::memcpy(msg, bytes, sizeof(T));
            return true;
        };
        c.in_place = true;
        return c;
    }

    template <typename T>
    codec::Codec customCodec()
    {
        uint64_t fingerprint = 0;
        if constexpr (message::HasOwnFingerprint<T>)
            fingerprint = lux_serialize_fingerprint(static_cast<const T*>(nullptr));

        codec::Codec c;
        c.id = codec::EncodingId(codec::Format::Custom, fingerprint);
        c.measure = [](const void* msg) -> size_t
        { return lux_serialized_size(*static_cast<const T*>(msg)); };
        c.write = [](const void* msg, void* dst, size_t size) -> bool
        { return lux_serialize(*static_cast<const T*>(msg), dst, size) == size; };
        c.read = [](void* msg, const void* bytes, size_t size) -> bool
        { return lux_deserialize(*static_cast<T*>(msg), bytes, size); };
        return c;
    }

    /// The encoding @p T brings with it, if any (see the top of this file).
    template <typename T>
    std::vector<codec::Codec> ownCodecs()
    {
        std::vector<codec::Codec> codecs;
        if constexpr (TriviallyCopyableMessage<T> || message::DeclaredBitwise<T>)
            codecs.push_back(nativeCodec<T>());
        else if constexpr (message::OwnBytes<T>)
            codecs.push_back(customCodec<T>());
        return codecs;
    }

    /// Every encoding an endpoint of @p T can offer: its own, then what the
    /// registered formats have for the message, in the order the formats
    /// were registered.
    template <typename T>
    std::vector<codec::Codec> codecsOf()
    {
        std::vector<codec::Codec> codecs = ownCodecs<T>();
        for (const codec::Codec& bound : codec::boundCodecs<T>(messageName<T>()))
        {
            bool own = false;
            for (const codec::Codec& c : codecs)
                own = own || c.id.format() == bound.id.format();
            if (!own)
                codecs.push_back(bound);
        }
        return codecs;
    }
} // namespace lux::communication::detail
