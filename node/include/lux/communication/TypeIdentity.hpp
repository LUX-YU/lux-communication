#pragma once
/// How a message type is identified to other processes — without RTTI.
///
/// Two endpoints of a topic only connect when their type hashes match, so the
/// name behind the hash must be the same in every process that should talk:
///
///   1. A name you declare (LUX_COMMUNICATION_MESSAGE_NAME).  The same in every
///      build, compiler and platform — required when the two sides are built
///      differently.
///   2. A name the type declares itself, with a function found by ADL:
///          std::string_view lux_message_name(const T*);
///      (how a message library names its types without knowing this header).
///   3. Otherwise lux::cxx::type_name<T>(), the compiler's spelling of the type.
///      Identical for processes built with the same toolchain; NOT guaranteed
///      to match between compilers (MSVC / GCC / Clang spell names differently).
#include <concepts>
#include <cstdint>
#include <string_view>
#include <type_traits>

#include <lux/cxx/compile_time/type_info.hpp>
#include <lux/communication/detail/Hash.hpp>

namespace lux::communication
{
    /// Customisation point: specialise with a `value` to pin a type's name.
    /// Prefer the LUX_COMMUNICATION_MESSAGE_NAME macro.
    template <typename T>
    struct MessageName
    {
    };

    namespace detail
    {

        template <typename T>
        concept HasDeclaredMessageName = requires {
            { MessageName<T>::value } -> std::convertible_to<std::string_view>;
        };

        template <typename T>
        concept HasAdlMessageName = requires {
            { lux_message_name(static_cast<const T*>(nullptr)) } -> std::convertible_to<std::string_view>;
        };

    } // namespace detail

    /// The name @p T is known by across processes (see the rules above).
    template <typename T>
    std::string_view messageName()
    {
        if constexpr (detail::HasDeclaredMessageName<T>)
            return MessageName<T>::value;
        else if constexpr (detail::HasAdlMessageName<T>)
            return lux_message_name(static_cast<const T*>(nullptr));
        else
            return lux::cxx::type_name<T>();
    }

    /// Hash that both endpoints of a topic must agree on before they connect:
    /// the message's name, and nothing of how it is laid out or written.
    /// That is the business of the encodings the two ends then have to share
    /// (detail/Codecs.hpp) — a struct's layout, for one, is part of the
    /// fingerprint of its Native encoding.
    template <typename T>
    uint64_t messageTypeHash()
    {
        return detail::fnv1a_64(messageName<T>());
    }

    namespace detail
    {
        /// What a typed endpoint tells its type-independent base about its message type.
        struct MessageType
        {
            std::string_view name; ///< messageName<T>()
            uint64_t hash;         ///< messageTypeHash<T>()
        };

        template <typename T>
        MessageType messageType()
        {
            return {messageName<T>(), messageTypeHash<T>()};
        }
    } // namespace detail
} // namespace lux::communication

/// Give @p Type a name that is the same in every build.  Use at global scope:
///
///     LUX_COMMUNICATION_MESSAGE_NAME(my::ImuSample, "my/ImuSample");
#define LUX_COMMUNICATION_MESSAGE_NAME(Type, Name)                                                                     \
    template <>                                                                                                        \
    struct lux::communication::MessageName<Type>                                                                       \
    {                                                                                                                  \
        static constexpr std::string_view value = Name;                                                                \
    }
