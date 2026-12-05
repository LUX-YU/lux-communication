#pragma once
/// flatbuffers, as a wire format of the communication library (component
/// codec_flatbuffers): an implementation of the codec interface, which a
/// program that wants it links and registers —
///
///     lux::communication::codec::registerFlatbuffers();
///
/// once, before its publishers and subscribers are created.  From then on an
/// endpoint of a built-in message struct offers flatbuffers to its peers, and
/// uses it with those that offer it too.
///
/// Two processes use it between them only when they were built from the same
/// schemas: a flatbuffers table finds its fields by their position, so a
/// different set of fields is a different encoding.
///
/// What else the component holds: the .fbs files of the built-in messages,
/// what flatc generates from them (<message>.fbs.h), the conversions between
/// those and the structs (flatbuffers/converter.hpp, flatbuffers/builtin.hpp, <message>.fb_conv.h), and the
/// CMake function that generates all of that for message structs of your own.
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

#include <flatbuffers/flatbuffers.h>

#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/codec/Registry.hpp>
#include <lux/communication/codec/flatbuffers/converter.hpp>
#include <lux/communication/codec/flatbuffers/visibility.h>

namespace lux::communication::codec
{
    /// The value flatbuffers' encodings travel under.
    inline constexpr Format kFlatbuffers = static_cast<Format>(3);

    /// Register flatbuffers with this process, and give the built-in messages
    /// their flatbuffers codecs.  Calling it again changes nothing.
    ///
    /// When several formats are registered, the one registered first is
    /// preferred.
    LUX_CODEC_FLATBUFFERS_PUBLIC void registerFlatbuffers();

    namespace detail
    {
        /// The buffer a message is built in.  One per thread, for all
        /// messages, kept between them: Clear() keeps its memory, so after
        /// the first image no frame allocates.
        LUX_CODEC_FLATBUFFERS_PUBLIC ::flatbuffers::FlatBufferBuilder& flatbuffersBuilder();

        /// A message struct as flatbuffers.
        template <typename ST>
        struct FlatbuffersCodec
        {
            using Table = flatbuffers::TableOf<ST>;

            // A flatbuffer is built from the back and its size is known when
            // it is done: so it is built here, and write() copies it out.
            static size_t measure(const void* msg)
            {
                auto& b = flatbuffersBuilder();
                b.Clear();
                b.Finish(flatbuffers::Converter<ST>::pack(b, *static_cast<const ST*>(msg)));
                return b.GetSize();
            }

            static bool write(const void*, void* dst, size_t size)
            {
                auto& b = flatbuffersBuilder();
                if (size != b.GetSize())
                    return false;
                std::memcpy(dst, b.GetBufferPointer(), size);
                return true;
            }

            static bool read(void* msg, const void* bytes, size_t size)
            {
                // A flatbuffer is read where it lies, and its numbers must
                // lie at addresses that suit them.  A transport hands the
                // payload over wherever its header ends: moved when needed.
                thread_local std::vector<uint64_t> aligned;
                if (reinterpret_cast<uintptr_t>(bytes) % alignof(uint64_t) != 0)
                {
                    aligned.resize((size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
                    if (size)
                        std::memcpy(aligned.data(), bytes, size);
                    bytes = aligned.data();
                }

                // Bytes from another process: every offset in them is
                // checked before anything follows it.
                ::flatbuffers::Verifier verifier(static_cast<const uint8_t*>(bytes), size);
                if (!verifier.VerifyBuffer<Table>(nullptr))
                    return false;
                flatbuffers::Converter<ST>::unpack(::flatbuffers::GetRoot<Table>(bytes), *static_cast<ST*>(msg));
                return true;
            }
        };
    } // namespace detail

    /// The codec that carries the struct @p ST as the table its
    /// flatbuffers::Converter names.
    ///
    /// @p schema_fingerprint tells apart builds whose schemas of the message
    /// differ (the generated code passes that of the message's .fbs file):
    /// two endpoints use the encoding only when theirs are equal.
    template <typename ST>
    Codec flatbuffersCodec(uint64_t schema_fingerprint)
    {
        Codec c;
        c.id      = EncodingId(kFlatbuffers, schema_fingerprint);
        c.measure = &detail::FlatbuffersCodec<ST>::measure;
        c.write   = &detail::FlatbuffersCodec<ST>::write;
        c.read    = &detail::FlatbuffersCodec<ST>::read;
        return c;
    }

    /// Give endpoints of @p ST, whose message is called @p message_name, the
    /// flatbuffers encoding.  (What the generated code calls for every
    /// message struct; by hand for a struct with a hand-written conversion.)
    template <typename ST>
    void bindFlatbuffers(std::string_view message_name, uint64_t schema_fingerprint)
    {
        // (Qualified: an unqualified bind<...>() with a std argument is std::bind.)
        ::lux::communication::codec::bind<ST>(message_name, flatbuffersCodec<ST>(schema_fingerprint));
    }
} // namespace lux::communication::codec
