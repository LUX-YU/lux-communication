#pragma once
/// MessageTraits — what the library makes of a message type at compile time.
///
/// TriviallyCopyableMessage<T>:
///   Its bytes are the message.  It crosses to other processes of the machine
///   as those bytes (no wire format needed), and can be loaned
///   (Publisher::loan()).
///
/// SmallValueMessage<T>:
///   Trivially copyable and at most kSmallValueMessageMaxSize bytes: passed by
///   value through a subscriber's queue, without a shared_ptr.  Every other
///   type goes behind a shared_ptr<T>: one object for all the subscribers of
///   a process, shared by reference count.
///
/// TimedMessage<T>:
///   It says when it was taken (lux_message_time()): what TimeOrderedExecutor
///   orders by.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <memory>

namespace lux::communication
{
    /// POD-like message: its bytes are the message.
    template <typename T>
    concept TriviallyCopyableMessage =
        std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T> && !std::is_pointer_v<T>;

    /// The largest message passed by value (SmallValueMessage).  A constant, not
    /// a setting: it decides the layout of Subscriber<T>, which every part of
    /// a program must agree on.
    inline constexpr size_t kSmallValueMessageMaxSize = 128;

    /// Small, trivially-copyable types, passed by value through the pub/sub
    /// pipeline without shared_ptr overhead.
    template <typename T>
    concept SmallValueMessage = TriviallyCopyableMessage<T> && sizeof(T) <= kSmallValueMessageMaxSize;

    namespace detail
    {
        /// What a subscriber's queue stores.
        ///   SmallValueMessage  →  T           (value, zero heap alloc)
        ///   otherwise          →  shared_ptr<T>
        template <typename T>
        using stored_msg_t = std::conditional_t<SmallValueMessage<T>, T, std::shared_ptr<T>>;

        /// How a queued message is handed to the callback inside the library.
        ///   SmallValueMessage  →  const T&          (pass by reference, no alloc)
        ///   otherwise          →  std::shared_ptr<T>
        /// (A user's callback takes const T& or std::shared_ptr<T>, whichever it
        /// is written with, for any T: Subscriber adapts it.)
        template <typename T>
        using callback_arg_t = std::conditional_t<SmallValueMessage<T>, const T&, std::shared_ptr<T>>;
    } // namespace detail

    // ── When a message was taken ──
    //
    // For executors that order by it (TimeOrderedExecutor), in nanoseconds.
    // A message says so through lux_message_time(), found by argument-
    // dependent lookup — this library defines none and knows no message:
    //
    //  - lux_message_time(msg), in the namespace of the message type; or
    //  - lux_message_time(msg.timestamp), in the namespace of the type of a
    //    member called timestamp.  builtin_msgs' TimestampS has one, so a
    //    struct with a TimestampS timestamp needs nothing of its own.
    //
    // Resolved when compiling: a timed message costs the function, inlined;
    // another costs nothing.  The time must be on the clock of the executor
    // that orders by it — TimeOrderedExecutor's is the system clock unless it
    // is given one; a message without a time of its own is given that
    // clock's time when the executor takes it.

    /// The message type has lux_message_time() of its own.
    template <typename T>
    concept HasMessageTime = requires(const T& msg) {
        { lux_message_time(msg) } -> std::convertible_to<uint64_t>;
    };

    /// The message type has a member timestamp whose type has lux_message_time().
    template <typename T>
    concept HasTimestampMember = requires(const T& msg) {
        { lux_message_time(msg.timestamp) } -> std::convertible_to<uint64_t>;
    };

    template <typename T>
    concept TimedMessage = HasMessageTime<T> || HasTimestampMember<T>;

    /// When @p msg was taken, in nanoseconds (see above).
    template <TimedMessage T>
    constexpr uint64_t messageTime(const T& msg)
    {
        if constexpr (HasMessageTime<T>)
            return static_cast<uint64_t>(lux_message_time(msg));
        else
            return static_cast<uint64_t>(lux_message_time(msg.timestamp));
    }
} // namespace lux::communication
