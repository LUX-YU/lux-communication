#include <lux/communication/Diagnostics.hpp>
#include <lux/communication/Report.hpp>
#include <lux/communication/detail/EventCount.hpp>

#include <atomic>
#include <cstdio>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>

namespace lux::communication
{
    namespace
    {
        struct Entry
        {
            DiagnosticCode   code;
            Severity         severity;
            std::string_view name;
            std::string_view message;
        };

        constexpr Severity W = Severity::Warning;
        constexpr Severity I = Severity::Info;

        // In the order of the enum (checked below).
        constexpr Entry kEntries[] = {
            {DiagnosticCode::DiscoveryUnavailable, W, "DiscoveryUnavailable",
             "discovery is unavailable, the node is limited to this process"},
            {DiagnosticCode::NoSharedMemory, W, "NoSharedMemory",
             "this platform has no shared memory between processes, the node is limited to this process"},
            {DiagnosticCode::NetworkInsteadOfSharedMemory, I, "NetworkInsteadOfSharedMemory",
             "this platform has no shared memory between processes: other processes on this machine are reached "
             "over the network, as other machines are"},
            {DiagnosticCode::CreatedAfterShutdown, W, "CreatedAfterShutdown",
             "the node was created after its domain (or the process) was shut down; it is stopped from the start"},

            {DiagnosticCode::NetworkSettingsIgnored, W, "NetworkSettingsIgnored",
             "a node asks for other network settings than the first one of the process did; discovery keeps the "
             "first"},
            {DiagnosticCode::RegistryFull, W, "RegistryFull",
             "the discovery registry is full, other processes cannot find this endpoint"},
            {DiagnosticCode::MulticastSendFailed, W, "MulticastSendFailed",
             "cannot set up the socket discovery packets are sent from; other machines will not find this process"},
            {DiagnosticCode::MulticastListenFailed, W, "MulticastListenFailed",
             "cannot listen for discovery packets, other machines will not be found"},

            {DiagnosticCode::EncodingUnavailable, W, "EncodingUnavailable",
             "an encoding asked for in the endpoint's options is not available for this message"},
            {DiagnosticCode::TooManyEncodings, W, "TooManyEncodings",
             "more encodings than an endpoint can announce; the last ones are left out"},
            {DiagnosticCode::TypeMismatch, W, "TypeMismatch",
             "not connecting to a peer on the topic: its message type differs"},
            {DiagnosticCode::NoCommonEncoding, W, "NoCommonEncoding",
             "not connecting to a peer on the topic: no encoding in common"},
            {DiagnosticCode::TopicNameTooLong, W, "TopicNameTooLong",
             "the topic name is too long to announce; the endpoint is reached only within its process"},

            {DiagnosticCode::TcpListenFailed, W, "TcpListenFailed",
             "cannot listen for subscribers on other machines; the publisher stays unreachable for them"},
            {DiagnosticCode::ShmRingCreateFailed, W, "ShmRingCreateFailed",
             "cannot create the SHM ring for a subscriber on this machine; it stays unconnected"},
            {DiagnosticCode::DataPoolCreateFailed, W, "DataPoolCreateFailed",
             "cannot create the SHM data pool, large messages are copied into each ring"},
            {DiagnosticCode::MessageUnencodable, W, "MessageUnencodable",
             "dropping a message that cannot be written for subscribers in other processes"},
            {DiagnosticCode::MessageTooLarge, W, "MessageTooLarge",
             "dropping messages too large for a ring slot while the SHM data pool is unavailable or full"},
            {DiagnosticCode::DataPoolStalled, W, "DataPoolStalled",
             "the SHM data pool stayed full for max_blocking_time; until it has room, large messages are copied "
             "into the rings, or dropped when they do not fit"},
            {DiagnosticCode::SubscriberStalled, W, "SubscriberStalled",
             "a subscriber on this machine took nothing for max_blocking_time; it is skipped until it has room "
             "again, and loses what is published meanwhile"},
            {DiagnosticCode::SubscriberProcessEnded, I, "SubscriberProcessEnded",
             "a subscriber's process on this machine has ended, sending to it stopped"},

            {DiagnosticCode::UdpSocketFailed, W, "UdpSocketFailed",
             "cannot open a socket for publishers on other machines; only their large and Reliable messages will "
             "arrive"},
            {DiagnosticCode::ConnectFailed, W, "ConnectFailed",
             "cannot connect to a publisher on another machine; only its small messages arrive until it answers "
             "(still trying)"},
            {DiagnosticCode::ShmRingOpenFailed, W, "ShmRingOpenFailed", "cannot open the SHM ring from a publisher"},
            {DiagnosticCode::DataPoolOpenFailed, W, "DataPoolOpenFailed",
             "cannot open the publisher's SHM data pool, large messages from it are dropped"},
            {DiagnosticCode::UnknownEncodingReceived, W, "UnknownEncodingReceived",
             "dropping messages in an encoding this subscriber does not have"},

            {DiagnosticCode::LateMessageDropped, W, "LateMessageDropped",
             "dropping a message older than one the time-ordered executor has delivered already; a larger time "
             "offset holds messages longer"},
            {DiagnosticCode::ClockMismatch, W, "ClockMismatch",
             "a message's time is more than a day off the time-ordered executor's clock: it goes at once or "
             "never; stamp messages with the executor's clock, or give the executor theirs"},
        };

        constexpr bool inOrder()
        {
            for (size_t i = 0; i < std::size(kEntries); ++i)
                if (static_cast<size_t>(kEntries[i].code) != i)
                    return false;
            return static_cast<size_t>(DiagnosticCode::ClockMismatch) + 1 == std::size(kEntries);
        }
        static_assert(inOrder(), "kEntries must list every DiagnosticCode, in order");

        const Entry& entryOf(DiagnosticCode code) noexcept
        {
            const auto i = static_cast<size_t>(code);
            return kEntries[i < std::size(kEntries) ? i : 0];
        }

        // ── The handler ──

        struct Installed
        {
            explicit Installed(DiagnosticHandler f) : fn(std::move(f)) {}
            DiagnosticHandler fn;
            std::atomic<int>  calls{0}; ///< threads inside fn
        };

        struct Sink
        {
            std::mutex                 mutex;
            std::shared_ptr<Installed> installed; ///< null: the default
        };

        /// Never destroyed: reports may come from threads that outlive the
        /// statics (a node destroyed during exit).
        Sink& sink()
        {
            static Sink* const s = new Sink();
            return *s;
        }

        /// The handler this thread is inside, if any.
        thread_local const Installed* t_inside = nullptr;
    }

    Severity severityOf(DiagnosticCode code) noexcept { return entryOf(code).severity; }
    std::string_view messageOf(DiagnosticCode code) noexcept { return entryOf(code).message; }
    std::string_view toString(DiagnosticCode code) noexcept { return entryOf(code).name; }

    void printDiagnostic(const Diagnostic& d) noexcept
    {
        // One fprintf: lines from several threads do not interleave.
        const auto s = [](std::string_view v) { return static_cast<int>(v.size()); };
        const char* const level = d.severity == Severity::Warning ? "warning" : "note";
        const char* const comma = !d.node.empty() && !d.topic.empty() ? ", " : "";
        const char* const colon = !d.node.empty() || !d.topic.empty() ? ": " : "";
        if (d.detail.empty())
            std::fprintf(stderr, "[lux::communication] %s: %.*s%s%.*s%s%.*s\n", level, s(d.node), d.node.data(), comma,
                         s(d.topic), d.topic.data(), colon, s(d.message), d.message.data());
        else
            std::fprintf(stderr, "[lux::communication] %s: %.*s%s%.*s%s%.*s (%.*s)\n", level, s(d.node),
                         d.node.data(), comma, s(d.topic), d.topic.data(), colon, s(d.message), d.message.data(),
                         s(d.detail), d.detail.data());
    }

    DiagnosticHandler setDiagnosticHandler(DiagnosticHandler handler)
    {
        auto next = handler ? std::make_shared<Installed>(std::move(handler)) : nullptr;
        std::shared_ptr<Installed> previous;
        {
            std::lock_guard lock(sink().mutex);
            previous = std::exchange(sink().installed, std::move(next));
        }
        if (!previous)
            return {};

        // Whoever is still inside it finishes first: it may use what the
        // caller is about to destroy.  The caller itself may be one of them.
        const int own = t_inside == previous.get() ? 1 : 0;
        detail::lifetimeEvents().waitUntil(
            [&] { return previous->calls.load(std::memory_order_acquire) == own; });
        if (own)
            return previous->fn; // running: copied, not moved out from under it
        return std::move(previous->fn);
    }

    void detail::report(DiagnosticCode code, About about, std::string_view particulars) noexcept
    {
        const Entry& entry = entryOf(code);
        const Diagnostic d{code, entry.severity, about.node, about.topic, entry.message, particulars};

        std::shared_ptr<Installed> handler;
        {
            std::lock_guard lock(sink().mutex);
            handler = sink().installed;
            if (handler)
                handler->calls.fetch_add(1, std::memory_order_relaxed);
        }
        if (!handler)
        {
            printDiagnostic(d);
            return;
        }

        if (t_inside)
        {
            printDiagnostic(d); // from inside a handler: not back into one
        }
        else
        {
            t_inside = handler.get();
            try
            {
                handler->fn(d);
            }
            catch (...)
            {
                // The report is the handler's; what it throws is not ours to pass on.
            }
            t_inside = nullptr;
        }
        handler->calls.fetch_sub(1, std::memory_order_release);
        detail::lifetimeEvents().notifyAll(); // setDiagnosticHandler() may be waiting for this call
    }
} // namespace lux::communication
