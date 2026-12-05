#pragma once
/// A message struct as bytes for another process of the same machine — with
/// no serialization library, and no conversion.
///
/// Between processes of one machine a message struct does not need a
/// portable format: both sides were (as a rule) built from the same headers
/// by the same compiler, and a fingerprint of the layout tells when they
/// were not.  So:
///
///   - a struct without dynamic data (a pose, an IMU sample: numbers, enums,
///     fixed-size arrays and matrices) crosses as its own bytes, one memcpy;
///   - a struct with dynamic data (an image, a vector of them) is written
///     field by field: the fixed parts as their bytes, the dynamic ones with
///     their length in front.  For an image that is its pixels, once.
///
/// Nothing here knows the communication library.  It finds the struct's
/// functions by ADL, under names it looks for in any message type:
///
///     lux_native_fingerprint(const T*)             "my bytes are the message"
///     lux_serialized_size / lux_serialize / lux_deserialize     otherwise
///
/// A message struct gets them from the *.meta.h that is generated for it
/// when the project is built, which describes the struct through two functions:
///
///     lux_visit_fields(visitor, msg)   calls visitor("name", msg.field) for
///                                      every field of the message
///     lux_field_types(const T*)        returns native::Fields<...> of the
///                                      types of all members (declared only)
///
/// and the rest follows from those, below.
///
/// Members may be numbers, enums, other described structs, std::string,
/// std::vector and std::array of these, and types that write themselves
/// (hooks.hpp: OwnBytes).  A type of another library is taught with a
/// specialization of native::Leaf; Eigen's matrices and quaternions are in
/// native_eigen.hpp, which a generated *.meta.h includes when a field needs it.
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "lux/communication/message/hooks.hpp"

namespace lux::communication::message::native
{
    /// The types of a struct's members.
    template <typename... F>
    struct Fields
    {
    };

    /// Where a value is written to (Leaf<T>::put).  Once a write did not fit,
    /// ok is false and nothing more is written.
    struct Writer
    {
        char* at;
        char* end;
        bool  ok = true;

        size_t left() const { return static_cast<size_t>(end - at); }

        void bytes(const void* from, size_t n)
        {
            if (!ok || left() < n)
            {
                ok = false;
                return;
            }
            if (n)
                std::memcpy(at, from, n);
            at += n;
        }
        void count(uint64_t n) { bytes(&n, sizeof(n)); }
    };

    /// Reads what another process wrote: nothing in it is trusted.  A
    /// length is checked against the bytes that are left before anything
    /// is sized by it.
    struct Reader
    {
        const char* at;
        const char* end;
        bool        ok = true;

        size_t left() const { return static_cast<size_t>(end - at); }

        void bytes(void* to, size_t n)
        {
            if (!ok || left() < n)
            {
                ok = false;
                return;
            }
            if (n)
                std::memcpy(to, at, n);
            at += n;
        }
        uint64_t count()
        {
            uint64_t n = 0;
            bytes(&n, sizeof(n));
            return n;
        }
        void fail() { ok = false; }
    };

    /// What Leaf<T>::describe() feeds everything that decides what the
    /// bytes of a T mean (FNV-1a, a round per number).
    struct Hasher
    {
        uint64_t value = kFnvOffset;

        void mix(uint64_t v) { value = fnvMix(value, v); }
        void text(std::string_view s)
        {
            for (const unsigned char c : s)
                mix(c);
            mix(0x100);
        }
    };

    /// How a member type of another library is carried.  Specialize it for
    /// the type (as native_eigen.hpp does for Eigen's), with:
    ///
    ///     static constexpr bool bitwise;            // its bytes are its value
    ///     static void describe(Hasher&);            // everything that decides what its bytes mean
    ///
    /// and, unless it is always bitwise, how a value is written:
    ///
    ///     static size_t size(const T&);
    ///     static void   put(Writer&, const T&);
    ///     static void   get(Reader&, T&);   // from bytes that are not trusted
    ///     static constexpr size_t least();          // the fewest bytes a value takes
    ///
    /// and, if get() sets the whole of a value that held another before:
    ///
    ///     static constexpr bool reads_into_used = true;
    ///
    /// Every translation unit that writes a struct with such a member must
    /// see the specialization.
    template <typename T>
    struct Leaf;

    template <typename T>
    concept HasLeaf = requires {
        { Leaf<T>::bitwise } -> std::convertible_to<bool>;
    };

    /// A struct described by lux_visit_fields / lux_field_types.
    template <typename T>
    concept Described = requires(const T& msg) {
        lux_field_types(static_cast<const T*>(nullptr));
    };

    namespace detail
    {
        template <typename T>
        struct IsBitwise : std::bool_constant<std::is_arithmetic_v<T> || std::is_enum_v<T>>
        {
        };

        template <typename List>
        struct AllBitwise : std::false_type
        {
        };
        template <typename... F>
        struct AllBitwise<Fields<F...>> : std::bool_constant<(IsBitwise<F>::value && ...)>
        {
        };

        // A described struct: when every member is.
        template <Described T>
        struct IsBitwise<T> : AllBitwise<decltype(lux_field_types(static_cast<const T*>(nullptr)))>
        {
        };

        // A type of another library: as its Leaf says.
        template <HasLeaf T>
        struct IsBitwise<T> : std::bool_constant<Leaf<T>::bitwise>
        {
        };

        template <typename T, size_t N>
        struct IsBitwise<std::array<T, N>> : IsBitwise<T>
        {
        };
    } // namespace detail

    /// A type whose bytes are its value: copying them to another process of
    /// the same build gives the same value there.
    template <typename T>
    concept Bitwise = detail::IsBitwise<T>::value;

    namespace detail
    {
        // ── Kinds of members ──

        template <typename T>
        struct IsVector : std::false_type
        {
        };
        template <typename E, typename A>
        struct IsVector<std::vector<E, A>> : std::true_type
        {
        };

        template <typename T>
        struct IsArray : std::false_type
        {
        };
        template <typename E, size_t N>
        struct IsArray<std::array<E, N>> : std::true_type
        {
        };

        // A type that writes itself (an image, say): hooks.hpp.
        using message::HasOwnFingerprint;
        using message::OwnBytes;

        template <typename T>
        size_t sizeOf(const T& value);
        template <typename T>
        void put(Writer& w, const T& value);
        template <typename T>
        void get(Reader& r, T& value);

        struct SizeVisitor
        {
            size_t total = 0;
            template <typename F>
            void operator()(std::string_view, const F& field) { total += sizeOf(field); }
        };
        struct PutVisitor
        {
            Writer& w;
            template <typename F>
            void operator()(std::string_view, const F& field) { put(w, field); }
        };
        struct GetVisitor
        {
            Reader& r;
            template <typename F>
            void operator()(std::string_view, F& field) { get(r, field); }
        };

        template <typename T>
        size_t sizeOf(const T& value)
        {
            if constexpr (Bitwise<T>)
            {
                return sizeof(T);
            }
            else if constexpr (Described<T>)
            {
                SizeVisitor visitor;
                lux_visit_fields(visitor, value);
                return visitor.total;
            }
            else if constexpr (IsVector<T>::value)
            {
                size_t total = sizeof(uint64_t);
                if constexpr (Bitwise<typename T::value_type>)
                    total += value.size() * sizeof(typename T::value_type);
                else
                    for (const auto& item : value)
                        total += sizeOf(item);
                return total;
            }
            else if constexpr (IsArray<T>::value)
            {
                size_t total = 0;
                for (const auto& item : value)
                    total += sizeOf(item);
                return total;
            }
            else if constexpr (std::same_as<T, std::string>)
            {
                return sizeof(uint64_t) + value.size();
            }
            else if constexpr (HasLeaf<T>)
            {
                return Leaf<T>::size(value);
            }
            else
            {
                static_assert(OwnBytes<T>, "message::native: a member type it has no way of writing (an Eigen type? include message/native_eigen.hpp)");
                return sizeof(uint64_t) + lux_serialized_size(value);
            }
        }

        template <typename T>
        void put(Writer& w, const T& value)
        {
            if constexpr (Bitwise<T>)
            {
                w.bytes(static_cast<const void*>(&value), sizeof(T));
            }
            else if constexpr (Described<T>)
            {
                PutVisitor visitor{w};
                lux_visit_fields(visitor, value);
            }
            else if constexpr (IsVector<T>::value)
            {
                w.count(value.size());
                if constexpr (Bitwise<typename T::value_type>)
                    w.bytes(static_cast<const void*>(value.data()), value.size() * sizeof(typename T::value_type));
                else
                    for (const auto& item : value)
                        put(w, item);
            }
            else if constexpr (IsArray<T>::value)
            {
                for (const auto& item : value)
                    put(w, item);
            }
            else if constexpr (std::same_as<T, std::string>)
            {
                w.count(value.size());
                w.bytes(value.data(), value.size());
            }
            else if constexpr (HasLeaf<T>)
            {
                Leaf<T>::put(w, value);
            }
            else
            {
                const size_t size = lux_serialized_size(value);
                w.count(size);
                if (!w.ok || w.left() < size || lux_serialize(value, w.at, size) != size)
                {
                    w.ok = false;
                    return;
                }
                w.at += size;
            }
        }

        /// The fewest bytes a value of @p T takes on the wire: what a count
        /// of them read from untrusted bytes is checked against, before room
        /// is made for them (a std::string takes 32 bytes in memory and at
        /// least 8 on the wire; a struct of 64 KiB of numbers, 64 KiB).
        template <typename T>
        constexpr size_t leastSize();

        template <typename... F>
        constexpr size_t leastSizeOf(const Fields<F...>*)
        {
            return (size_t{0} + ... + leastSize<F>());
        }

        template <typename T>
        constexpr size_t leastSize()
        {
            if constexpr (Bitwise<T>)
                return sizeof(T);
            else if constexpr (Described<T>)
                return leastSizeOf(static_cast<const decltype(lux_field_types(static_cast<const T*>(nullptr)))*>(nullptr));
            else if constexpr (IsVector<T>::value || std::same_as<T, std::string>)
                return sizeof(uint64_t); // its count, and maybe nothing else
            else if constexpr (IsArray<T>::value)
                return std::tuple_size_v<T> * leastSize<typename T::value_type>();
            else if constexpr (HasLeaf<T>)
                return Leaf<T>::least();
            else
                return sizeof(uint64_t); // writes itself: its length
        }

        /// Whether get() sets the whole of a value that held another message
        /// before (as a fresh one would be set): what lets a value be read
        /// into again instead of made anew, its buffers kept.  Every member
        /// must; a type of another library or one that writes itself says so
        /// itself (Leaf<T>::reads_into_used, lux_deserialize_reuses()).
        template <typename T>
        constexpr bool readsIntoUsed();

        template <typename... F>
        constexpr bool allReadIntoUsed(const Fields<F...>*)
        {
            return (true && ... && readsIntoUsed<F>());
        }

        template <typename T>
        constexpr bool readsIntoUsed()
        {
            if constexpr (Bitwise<T>)
                return true;
            else if constexpr (Described<T>)
                return allReadIntoUsed(static_cast<const decltype(lux_field_types(static_cast<const T*>(nullptr)))*>(nullptr));
            else if constexpr (IsVector<T>::value || IsArray<T>::value)
                return readsIntoUsed<typename T::value_type>();
            else if constexpr (std::same_as<T, std::string>)
                return true;
            else if constexpr (HasLeaf<T>)
            {
                if constexpr (requires { { Leaf<T>::reads_into_used } -> std::convertible_to<bool>; })
                    return Leaf<T>::reads_into_used;
                else
                    return false;
            }
            else
                return message::DeserializesIntoUsed<T>;
        }

        template <typename T>
        void get(Reader& r, T& value)
        {
            if constexpr (Bitwise<T>)
            {
                r.bytes(static_cast<void*>(&value), sizeof(T));
            }
            else if constexpr (Described<T>)
            {
                GetVisitor visitor{r};
                lux_visit_fields(visitor, value);
            }
            else if constexpr (IsVector<T>::value)
            {
                using Item = typename T::value_type;
                const uint64_t n = r.count();
                if constexpr (Bitwise<Item>)
                {
                    if (!r.ok || n > r.left() / sizeof(Item))
                        return r.fail();
                    value.resize(static_cast<size_t>(n));
                    r.bytes(static_cast<void*>(value.data()), static_cast<size_t>(n) * sizeof(Item));
                }
                else
                {
                    // Every item takes at least leastSize<Item>() bytes: a
                    // count beyond what is left could hold is not a count —
                    // and is not made room for (reserve() below).
                    constexpr size_t least = leastSize<Item>() > 0 ? leastSize<Item>() : 1;
                    if (!r.ok || n > r.left() / least)
                        return r.fail();
                    if constexpr (readsIntoUsed<Item>())
                    {
                        // Read into the items already there: an image keeps
                        // its pixel buffer when its shape is the same.
                        value.resize(static_cast<size_t>(n));
                        for (auto& item : value)
                        {
                            if (!r.ok)
                                break;
                            get(r, item);
                        }
                    }
                    else
                    {
                        value.clear();
                        value.reserve(static_cast<size_t>(n));
                        for (uint64_t i = 0; i < n && r.ok; ++i)
                            get(r, value.emplace_back());
                    }
                }
            }
            else if constexpr (IsArray<T>::value)
            {
                for (auto& item : value)
                    get(r, item);
            }
            else if constexpr (std::same_as<T, std::string>)
            {
                const uint64_t n = r.count();
                if (!r.ok || n > r.left())
                    return r.fail();
                value.assign(r.at, static_cast<size_t>(n));
                r.at += n;
            }
            else if constexpr (HasLeaf<T>)
            {
                Leaf<T>::get(r, value);
            }
            else
            {
                const uint64_t size = r.count();
                if (!r.ok || size > r.left() || !lux_deserialize(value, r.at, static_cast<size_t>(size)))
                    return r.fail();
                r.at += size;
            }
        }

        template <typename T>
        void describe(Hasher& h, const T& sample);

        template <typename Owner>
        struct DescribeVisitor
        {
            Hasher&      h;
            const Owner& owner;
            bool         with_offsets;

            template <typename F>
            void operator()(std::string_view name, const F& field)
            {
                h.text(name);
                if (with_offsets)
                    h.mix(static_cast<uint64_t>(reinterpret_cast<const char*>(&field) -
                                                reinterpret_cast<const char*>(&owner)));
                describe(h, field);
            }
        };

        /// Everything about @p T that decides what its bytes mean.
        template <typename T>
        void describe(Hasher& h, const T& sample)
        {
            if constexpr (std::is_enum_v<T>)
            {
                h.mix('e');
                h.mix(sizeof(T));
            }
            else if constexpr (std::is_arithmetic_v<T>)
            {
                h.mix(std::is_floating_point_v<T> ? 'f' : (std::is_signed_v<T> ? 'i' : 'u'));
                h.mix(sizeof(T));
            }
            else if constexpr (Described<T>)
            {
                h.mix('{');
                // Where the fields lie matters only when the struct is
                // copied as it lies.
                if (Bitwise<T>)
                {
                    h.mix(sizeof(T));
                    h.mix(alignof(T));
                }
                DescribeVisitor<T> visitor{h, sample, Bitwise<T>};
                lux_visit_fields(visitor, sample);
                h.mix('}');
            }
            else if constexpr (HasLeaf<T>)
            {
                Leaf<T>::describe(h);
            }
            else if constexpr (IsVector<T>::value)
            {
                h.mix('V');
                describe(h, typename T::value_type{});
            }
            else if constexpr (IsArray<T>::value)
            {
                h.mix('A');
                h.mix(std::tuple_size_v<T>);
                describe(h, typename T::value_type{});
            }
            else if constexpr (std::same_as<T, std::string>)
            {
                h.mix('S');
            }
            else
            {
                static_assert(OwnBytes<T>, "message::native: a member type it has no way of describing (an Eigen type? include message/native_eigen.hpp)");
                h.mix('O');
                if constexpr (HasOwnFingerprint<T>)
                    h.mix(lux_serialize_fingerprint(static_cast<const T*>(nullptr)));
            }
        }
    } // namespace detail

    /// What two processes must agree on to exchange @p T as written here:
    /// the fields and their types — and, for a struct that is copied as it
    /// lies, its size and where every field is.
    template <typename T>
    uint64_t fingerprint()
    {
        Hasher h;
        h.mix(std::endian::native == std::endian::little ? 1 : 2);
        const T sample{};
        detail::describe(h, sample);
        return h.value;
    }

    /// The size of @p msg as written by write().
    template <typename T>
    size_t size(const T& msg)
    {
        return detail::sizeOf(msg);
    }

    /// Write @p msg to @p dst, which has room for @p max bytes.  Returns the
    /// bytes written; 0 when they do not fit.
    template <typename T>
    size_t write(const T& msg, void* dst, size_t max)
    {
        const size_t needed = detail::sizeOf(msg);
        if (needed > max)
            return 0;
        Writer w{static_cast<char*>(dst), static_cast<char*>(dst) + needed};
        detail::put(w, msg);
        return w.ok && w.at == w.end ? needed : 0;
    }

    /// Fill @p msg from @p len bytes.  False when they are not a message of
    /// this type; nothing outside them is read either way.
    template <typename T>
    bool read(T& msg, const void* src, size_t len)
    {
        Reader r{static_cast<const char*>(src), static_cast<const char*>(src) + len};
        detail::get(r, msg);
        return r.ok && r.at == r.end;
    }

    /// read() sets the whole of a @p T that held another message before, as
    /// it would a fresh one — a receiver may read into a used value and keep
    /// its buffers (an image's pixels, a vector's capacity).  True for
    /// numbers, enums, strings, vectors and arrays of such, described
    /// structs of such; a Leaf or a type that writes itself says so itself.
    template <typename T>
    concept ReadsIntoUsed = detail::readsIntoUsed<T>();
} // namespace lux::communication::message::native

/// The functions the communication library looks for, for the described
/// struct @p Type.  Used in the namespace of the struct (ADL finds them
/// there), by the generated *.meta.h.
///
/// Which of the two sets applies follows from the struct itself: its bytes,
/// when every member's bytes are its value; field by field otherwise.
#define LUX_MESSAGE_NATIVE_HOOKS(Type)                                                             \
    template <std::same_as<Type> M>                                                                     \
        requires ::lux::communication::message::native::Bitwise<M>                                 \
    uint64_t lux_native_fingerprint(const M*)                                                           \
    {                                                                                                   \
        return ::lux::communication::message::native::fingerprint<M>();                            \
    }                                                                                                   \
    template <std::same_as<Type> M>                                                                     \
        requires(!::lux::communication::message::native::Bitwise<M>)                               \
    uint64_t lux_serialize_fingerprint(const M*)                                                        \
    {                                                                                                   \
        return ::lux::communication::message::native::fingerprint<M>();                            \
    }                                                                                                   \
    template <std::same_as<Type> M>                                                                     \
        requires(!::lux::communication::message::native::Bitwise<M>)                               \
    size_t lux_serialized_size(const M& msg)                                                            \
    {                                                                                                   \
        return ::lux::communication::message::native::size(msg);                                   \
    }                                                                                                   \
    template <std::same_as<Type> M>                                                                     \
        requires(!::lux::communication::message::native::Bitwise<M>)                               \
    size_t lux_serialize(const M& msg, void* dst, size_t max)                                           \
    {                                                                                                   \
        return ::lux::communication::message::native::write(msg, dst, max);                        \
    }                                                                                                   \
    template <std::same_as<Type> M>                                                                     \
        requires(!::lux::communication::message::native::Bitwise<M>)                               \
    bool lux_deserialize(M& msg, const void* src, size_t len)                                           \
    {                                                                                                   \
        return ::lux::communication::message::native::read(msg, src, len);                         \
    }
