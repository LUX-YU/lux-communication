#pragma once
/// A message struct into a flatbuffer, and back (component codec_flatbuffers).
///
/// flatbuffers::Converter<ST> says how the C++ type ST is written into a
/// flatbuffer, and read back:
///
///     using Stored = what a table that contains an ST holds for it:
///                      the number itself, a flatbuffers struct by value,
///                      or the offset of something written earlier;
///     static Stored pack(::flatbuffers::FlatBufferBuilder&, const ST&);
///     static void   unpack(<what the table's accessor returns>, ST&);
///     using Table  = the flatbuffers table, for a type that is one (a
///                      message, an image): what can be the root of a buffer.
///                      flatbuffers::TableOf<ST> names it.
///
/// It is specialised here for numbers, strings, vectors and arrays; in the
/// generated <message>.fb_conv.h for each message struct (see
/// cmake/lux_flatbuffers_messages.cmake), which converts each field with the
/// specialisation for its type; and for the types the built-in messages are
/// built from — the Eigen aliases, images — in flatbuffers/builtin.hpp, which a
/// generated header includes when a field needs it.  A type of your own that
/// a struct of yours uses as a field needs one written by you (for a table:
/// LUX_FLATBUFFERS_CONVERTER, below).  A message is a table, so it can stand
/// alone as a buffer:
///
///     ::flatbuffers::FlatBufferBuilder builder;
///     builder.Finish(flatbuffers::pack(builder, imu));        // ImuS -> bytes
///     ...
///     flatbuffers::unpack(::flatbuffers::GetRoot<builtin_msgs::sensor_msgs::fbs::Imu>(bytes), imu);
///
/// (Here `flatbuffers` is lux::communication::codec::flatbuffers, and
/// `::flatbuffers` the library's own namespace.)
///
/// Reading does not check the buffer: bytes that come from somewhere else
/// go through ::flatbuffers::Verifier first.  What a verified message says
/// of itself is still not taken on trust — an image whose data is not what
/// its shape calls for comes out empty.
#include <array>
#include <cstddef>
#include <string>
#include <type_traits>
#include <vector>

#include <flatbuffers/flatbuffers.h>

namespace lux::communication::codec::flatbuffers
{
    template <typename ST, typename = void>
    struct Converter;

    /// The flatbuffers table @p ST is written as (for a type that is one).
    template <typename ST>
    using TableOf = typename Converter<ST>::Table;

    namespace detail
    {
        /// What a vector in a buffer holds for an item a table would store
        /// as S: an offset as it is; a flatbuffers struct inline, read by its
        /// address.
        template <typename S>
        struct VectorItem
        {
            using type = const S*;
            static constexpr bool by_offset = false;
        };
        template <typename T>
        struct VectorItem<::flatbuffers::Offset<T>>
        {
            using type = ::flatbuffers::Offset<T>;
            static constexpr bool by_offset = true;
        };

        template <typename Item>
        auto createVector(::flatbuffers::FlatBufferBuilder& builder, const Item* items, size_t count)
        {
            if constexpr (VectorItem<Item>::by_offset)
                return builder.CreateVector(items, count);
            else
                return builder.CreateVectorOfStructs(items, count);
        }
    } // namespace detail

    /// @p in into @p builder: what a table stores for it.  For a message
    /// struct that is the offset of its table — what Finish() takes.
    template <typename ST>
    auto pack(::flatbuffers::FlatBufferBuilder& builder, const ST& in)
    {
        return Converter<ST>::pack(builder, in);
    }

    /// The reverse, from a table (or struct) of a verified buffer.
    template <typename FB, typename ST>
    void unpack(const FB* in, ST& out)
    {
        Converter<ST>::unpack(in, out);
    }

    // ── Numbers ──

    template <typename T>
    struct Converter<T, std::enable_if_t<std::is_arithmetic_v<T>>>
    {
        using Stored = T;
        static T    pack(::flatbuffers::FlatBufferBuilder&, T in) noexcept { return in; }
        static void unpack(T in, T& out) noexcept { out = in; }
    };

    // ── Strings, and vectors and arrays of tables and of structs ──
    // (Not of numbers: the generator does not take such fields.)

    template <>
    struct Converter<std::string>
    {
        using Stored = ::flatbuffers::Offset<::flatbuffers::String>;
        static Stored pack(::flatbuffers::FlatBufferBuilder& builder, const std::string& in)
        {
            return builder.CreateString(in);
        }
        static void unpack(const ::flatbuffers::String* in, std::string& out)
        {
            if (in)
                out.assign(in->data(), in->size());
            else
                out.clear();
        }
    };

    template <typename ST>
    struct Converter<std::vector<ST>>
    {
        static_assert(!std::is_arithmetic_v<ST>, "a std::vector of numbers is not a field the conversions take");
        using Item   = typename Converter<ST>::Stored; // an offset, or a struct
        using Held   = typename detail::VectorItem<Item>::type;
        using Stored = ::flatbuffers::Offset<::flatbuffers::Vector<Held>>;

        static Stored pack(::flatbuffers::FlatBufferBuilder& builder, const std::vector<ST>& in)
        {
            std::vector<Item> items;
            items.reserve(in.size());
            for (const ST& item : in)
                items.push_back(Converter<ST>::pack(builder, item));
            return detail::createVector(builder, items.data(), items.size());
        }
        static void unpack(const ::flatbuffers::Vector<Held>* in, std::vector<ST>& out)
        {
            out.clear();
            if (!in)
                return;
            out.reserve(in->size());
            for (const auto* item : *in)
                Converter<ST>::unpack(item, out.emplace_back());
        }
    };

    /// A fixed number of them is a vector in the buffer too.  One that holds
    /// fewer leaves the rest empty; what it holds more is left out.
    template <typename ST, size_t N>
    struct Converter<std::array<ST, N>>
    {
        static_assert(!std::is_arithmetic_v<ST>, "a std::array of numbers is not a field the conversions take");
        using Item   = typename Converter<ST>::Stored; // an offset, or a struct
        using Held   = typename detail::VectorItem<Item>::type;
        using Stored = ::flatbuffers::Offset<::flatbuffers::Vector<Held>>;

        static Stored pack(::flatbuffers::FlatBufferBuilder& builder, const std::array<ST, N>& in)
        {
            std::array<Item, N> items;
            for (size_t i = 0; i < N; ++i)
                items[i] = Converter<ST>::pack(builder, in[i]);
            return detail::createVector(builder, items.data(), N);
        }
        static void unpack(const ::flatbuffers::Vector<Held>* in, std::array<ST, N>& out)
        {
            for (size_t i = 0; i < N; ++i)
            {
                const bool there = in && i < in->size();
                Converter<ST>::unpack(there ? in->Get(static_cast<::flatbuffers::uoffset_t>(i)) : nullptr, out[i]);
            }
        }
    };
} // namespace lux::communication::codec::flatbuffers

/// Declare the conversion of @p Struct to the flatbuffers table @p TableType,
/// in the global namespace: its two functions are then defined in a source
/// file, as
///
///     auto lux::communication::codec::flatbuffers::Converter<Struct>::pack(::flatbuffers::FlatBufferBuilder& builder, const Struct& in) -> Stored { ... }
///     void lux::communication::codec::flatbuffers::Converter<Struct>::unpack(const Table* in, Struct& out) { ... }
///
/// (unpack() gets null for a table that is not there: give out a default
/// value then).  @p Export: what marks the exported symbols of the library
/// they are compiled into, or nothing.
#define LUX_FLATBUFFERS_CONVERTER_EXPORTED(Export, Struct, TableType)                              \
    template <>                                                                                    \
    struct Export lux::communication::codec::flatbuffers::Converter<Struct>                        \
    {                                                                                              \
        using Table  = TableType;                                                                  \
        using Stored = ::flatbuffers::Offset<Table>;                                               \
        static Stored pack(::flatbuffers::FlatBufferBuilder& builder, const Struct& in);           \
        static void   unpack(const Table* in, Struct& out);                                        \
    }
#define LUX_FLATBUFFERS_CONVERTER(Struct, TableType) LUX_FLATBUFFERS_CONVERTER_EXPORTED(, Struct, TableType)
