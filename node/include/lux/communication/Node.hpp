#pragma once
/// Node — where publishers and subscribers are created.
///
///   lux::communication::Node node("my_node");
///   auto pub = node.createPublisher<MyMsg>("topic");
///   auto sub = node.createSubscriber<MyMsg>("topic", [](const MyMsg& m) { ... });
///
///   lux::communication::SingleThreadedExecutor exec;
///   exec.addNode(node);
///   exec.spin();
///
/// A publisher and a subscriber of the same topic find each other wherever
/// they are — in this process, in another process on this machine, on another
/// machine — as far as NodeOptions::reach allows.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <lux/communication/CallbackGroup.hpp>
#include <lux/communication/Diagnostics.hpp>
#include <lux/communication/Domain.hpp>
#include <lux/communication/NodeOptions.hpp>
#include <lux/communication/PublisherOptions.hpp>
#include <lux/communication/SubscriberOptions.hpp>
#include <lux/communication/detail/EndpointKey.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication
{
    class CallbackGroup;
    namespace detail { struct Access; }

    template <typename T> class Publisher;
    template <typename T> class Subscriber;

    class Node;
    LUX_COMMUNICATION_PUBLIC void spin(Node& node);
    LUX_COMMUNICATION_PUBLIC void spinWhile(Node& node, const std::atomic<bool>& keep_going);

    class LUX_COMMUNICATION_PUBLIC Node
    {
    public:
        explicit Node(const std::string& name,
                      Domain& domain = Domain::defaultDomain(),
                      const NodeOptions& opts = {});

        /// Stops the node (see stop()), leaves its executor, and lets go of
        /// what may outlive it: the handles of its publishers and subscribers
        /// (stopped by then) and callback groups created by the caller.
        ~Node();

        Node(const Node&)            = delete;
        Node& operator=(const Node&) = delete;

        const std::string& name() const;

        /// Which of the nodes of this process it is: 1 for the first one
        /// created, and so on, never reused while the process lives.
        uint32_t index() const;

        Domain&       domain();
        const Domain& domain() const;

        /// The callback group subscribers are created in unless told
        /// otherwise (MutuallyExclusive).
        CallbackGroup& defaultCallbackGroup();

        /// Create a typed publisher.  It lives as long as the returned
        /// handle: dropping the last copy stops and destroys it.
        template <typename T>
        [[nodiscard]] std::shared_ptr<Publisher<T>> createPublisher(
            const std::string& topic_name,
            const PublisherOptions& opts = {});

        /// Create a typed subscriber.  It lives as long as the returned
        /// handle: dropping the last copy unsubscribes — callbacks stop, as
        /// with Subscriber::stop() — and destroys it.  Not from the
        /// subscriber's own callback, though, which would be destroying the
        /// object it runs on; call stop() there.
        ///
        /// @p callback takes the message as `const T&` or as
        /// `std::shared_ptr<T>` (or `std::shared_ptr<const T>`), whichever
        /// it is written for; one that could take either gets the reference.
        /// The pointer is for keeping a message beyond the callback without
        /// copying it.  @p filter, when given, decides per message whether
        /// it is queued at all.
        template <typename T, typename Func>
        [[nodiscard]] std::shared_ptr<Subscriber<T>> createSubscriber(
            const std::string& topic_name,
            Func&& callback,
            const SubscriberOptions& opts = {},
            std::function<bool(const T&)> filter = nullptr);

        /// The same, in @p group instead of the default callback group.
        /// The group must outlive the subscriber's last callback: stop the
        /// subscriber, or drop its handle, before the group goes.
        template <typename T, typename Func>
        [[nodiscard]] std::shared_ptr<Subscriber<T>> createSubscriber(
            const std::string& topic_name,
            Func&& callback,
            CallbackGroup& group,
            const SubscriberOptions& opts = {},
            std::function<bool(const T&)> filter = nullptr);

        /// The options the node was created with.
        const NodeOptions& options() const;

        /// How far this node actually reaches.  Normally options().reach; it is
        /// Reach::Process when discovery could not be started, in which case
        /// the node still works for same-process communication and a warning
        /// is printed.
        ///
        /// On a platform without named shared memory (Android) other
        /// processes on this machine are not reached through it:
        /// Reach::Machine becomes Reach::Process, and with Reach::Network
        /// they are reached over the network, as other machines are.  A
        /// warning says so.
        Reach reach() const;

        /// Stop every publisher and subscriber of the node (their stop()) and
        /// its IO thread, and end a spin(node) / spinWhile(node) of it.  Safe
        /// while the node's executor is spinning and while other threads
        /// publish through its publishers; the handles stay valid, and do
        /// nothing from here on.
        void stop();

        /// The node's internals: an incomplete type outside the library,
        /// which reaches them through detail::Access.
        struct Impl;

    private:
        friend struct detail::Access;
        std::unique_ptr<Impl> impl_;
    };

    // ── For programs with one node and nothing else to do ──

    /// Run @p node's callbacks on the calling thread until the node is
    /// stopped (node.stop(), from any thread or a callback), with an executor
    /// of this call's own — as rclcpp::spin(node).  Returns at once when the
    /// node is stopped already, or has an executor (rclcpp throws).
    LUX_COMMUNICATION_PUBLIC void spin(Node& node);
    /// The same for as long as @p keep_going stays true (looked at between
    /// callbacks, and at least every 10 ms).
    LUX_COMMUNICATION_PUBLIC void spinWhile(Node& node, const std::atomic<bool>& keep_going);
}

// ── Template implementation ─────────────────────────────────────────────
#include <lux/communication/Publisher.hpp>
#include <lux/communication/Subscriber.hpp>

namespace lux::communication
{
    template <typename T>
    std::shared_ptr<Publisher<T>> Node::createPublisher(
        const std::string& topic_name, const PublisherOptions& opts)
    {
        return std::make_shared<Publisher<T>>(detail::EndpointKey{}, topic_name, *this, opts);
    }

    template <typename T, typename Func>
    std::shared_ptr<Subscriber<T>> Node::createSubscriber(
        const std::string& topic_name, Func&& callback,
        const SubscriberOptions& opts, std::function<bool(const T&)> filter)
    {
        return createSubscriber<T>(topic_name, std::forward<Func>(callback),
                                   defaultCallbackGroup(), opts, std::move(filter));
    }

    template <typename T, typename Func>
    std::shared_ptr<Subscriber<T>> Node::createSubscriber(
        const std::string& topic_name, Func&& callback,
        CallbackGroup& group, const SubscriberOptions& opts,
        std::function<bool(const T&)> filter)
    {
        return std::make_shared<Subscriber<T>>(
            detail::EndpointKey{}, topic_name, *this, std::forward<Func>(callback), group, opts, std::move(filter));
    }
}
