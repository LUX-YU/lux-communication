#pragma once
#include <cstddef>
#include <memory>
#include <string>

#include <lux/cxx/compile_time/type_info.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication
{
    class TopicBase;
    namespace detail { struct Access; }
    using TopicSptr = std::shared_ptr<TopicBase>;

    /// A communication space: endpoints find each other only within one
    /// domain.  Must outlive the nodes created in it.
    class LUX_COMMUNICATION_PUBLIC Domain
    {
    public:
        explicit Domain(size_t id);
        ~Domain();

        Domain(const Domain&)            = delete;
        Domain& operator=(const Domain&) = delete;

        size_t id() const;

        /// Stop every node of the domain (Node::stop()) and the executors
        /// they are in: spin(node), spinWhile(node) and an executor's spin()
        /// return — as rclcpp's Context::shutdown().  For good: a node
        /// created in the domain afterwards is stopped from the start (and
        /// says so: CreatedAfterShutdown), and an executor holding one of its
        /// nodes does not spin.  Returns once every node is stopped.  From
        /// any thread, a callback too; not from a signal handler (see
        /// lux::communication::shutdown()).
        void shutdown();

        /// False once shutdown() has been called — this one, or the process's.
        bool ok() const;

        /// Domain 0, which a node is created in unless told otherwise.  One
        /// for the process, whichever module asks.
        static Domain& defaultDomain();

        /// The domain's internals: an incomplete type outside the library,
        /// which reaches them through detail::Access.
        struct Impl;

    private:
        friend struct detail::Access;

        // For the endpoints created in the domain.
        template <typename T> friend class Publisher;
        template <typename T> friend class Subscriber;

        /// The topic @p name for message type @p T, created on first use.  It
        /// lives as long as somebody holds it; asked for again after that, it
        /// is created anew.
        template <typename T>
        TopicSptr createOrGetTopic(const std::string& name)
        {
            return createOrGetTopic(name, lux::cxx::make_basic_type_info<T>());
        }
        TopicSptr createOrGetTopic(const std::string& name, const lux::cxx::basic_type_info& type);

        std::unique_ptr<Impl> impl_;
    };

    /// Shut down every domain of the process (Domain::shutdown()), and the
    /// ones created afterwards — as rclcpp::shutdown().  For good.
    ///
    /// Not from a signal handler: it takes locks, and waits for the nodes
    /// to stop.  The library installs no handler; to end on Ctrl-C, call it
    /// from a thread of your own that the signal wakes (POSIX: sigwait();
    /// Windows: the handler of signal() or SetConsoleCtrlHandler() runs on
    /// a thread of its own already) — see the README.
    LUX_COMMUNICATION_PUBLIC void shutdown();

    /// False once shutdown() has been called — as rclcpp::ok().
    LUX_COMMUNICATION_PUBLIC bool ok();
}
