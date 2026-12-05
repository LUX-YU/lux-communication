#pragma once
/// Diagnostics — what the library reports about problems it has handled
/// itself but the user should know of: a peer it does not connect to, a
/// transport it could not set up, messages it had to drop.
///
/// Each report is a Diagnostic with a code from the list below.  By default
/// it is printed to stderr as one line; setDiagnosticHandler() sends them
/// elsewhere (a logger, a test that checks for one).
///
///     comm::setDiagnosticHandler([](const comm::Diagnostic& d) {
///         my_log(d.severity == comm::Severity::Warning ? WARN : INFO,
///                "{} {}: {} ({})", d.node, d.topic, d.message, d.detail);
///     });
///
/// A condition that persists is reported when it starts, not on every
/// message while it lasts; one that clears and comes back is reported again.
#include <cstdint>
#include <functional>
#include <string_view>

#include <lux/communication/visibility.h>

namespace lux::communication
{
    enum class Severity : uint8_t
    {
        Info,    ///< works, but perhaps not as one would expect
        Warning, ///< something does not work: a peer unconnected, messages dropped
    };

    /// Everything the library reports.  The text of each is Diagnostic::message.
    enum class DiagnosticCode : uint16_t
    {
        // ── A node ──
        DiscoveryUnavailable,         ///< W: the node is limited to this process
        NoSharedMemory,               ///< W: no shared memory on this platform, the node is limited to this process
        NetworkInsteadOfSharedMemory, ///< I: no shared memory on this platform, this machine's processes are reached over the network
        CreatedAfterShutdown,         ///< W: the node's domain was shut down: it is stopped from the start

        // ── Discovery (the process) ──
        NetworkSettingsIgnored, ///< W: a node asks for other network settings than the first one did
        RegistryFull,           ///< W: other processes cannot find an endpoint
        MulticastSendFailed,    ///< W: other machines will not find this process
        MulticastListenFailed,  ///< W: other machines will not be found

        // ── An endpoint and its peers ──
        EncodingUnavailable, ///< W: an encoding the options ask for is not there for this message
        TooManyEncodings,    ///< W: more encodings than an announcement holds
        TypeMismatch,        ///< W: a peer on the topic has another message type: not connected
        NoCommonEncoding,    ///< W: a peer shares no encoding with us: not connected
        TopicNameTooLong,    ///< W: the topic name is too long to announce: the endpoint stays within its process

        // ── A publisher ──
        TcpListenFailed,        ///< W: subscribers on other machines cannot connect
        ShmRingCreateFailed,    ///< W: a subscriber on this machine stays unconnected
        DataPoolCreateFailed,   ///< W: large messages are copied into each ring
        MessageUnencodable,     ///< W: a message that cannot be written is dropped for other processes
        MessageTooLarge,        ///< W: messages too large for a ring slot are dropped while the pool is unavailable or full
        DataPoolStalled,        ///< W: (Reliable) the pool stayed full for max_blocking_time
        SubscriberStalled,      ///< W: (Reliable) a subscriber took nothing for max_blocking_time and is skipped
        SubscriberProcessEnded, ///< I: a subscriber's process on this machine has ended

        // ── A subscriber ──
        UdpSocketFailed,         ///< W: a socket for publishers on other machines could not be opened
        ConnectFailed,           ///< W: a publisher on another machine does not answer (still trying)
        ShmRingOpenFailed,       ///< W: a publisher's ring could not be opened
        DataPoolOpenFailed,      ///< W: a publisher's data pool could not be opened: its large messages are dropped
        UnknownEncodingReceived, ///< W: messages in an encoding this subscriber does not have are dropped

        // ── An executor ──
        LateMessageDropped, ///< W: (TimeOrderedExecutor) a message older than one delivered already is dropped
        ClockMismatch,      ///< W: (TimeOrderedExecutor) a message's time is more than a day off the executor's clock
    };

    /// One report.  The views are valid for the duration of the handler call.
    struct Diagnostic
    {
        DiagnosticCode   code;
        Severity         severity; ///< follows from the code
        std::string_view node;     ///< the node it concerns; empty for the process as a whole
        std::string_view topic;    ///< the topic it concerns; empty when none
        std::string_view message;  ///< what happened: the same text for every report of this code
        std::string_view detail;   ///< the particulars: which peer, which port, which error (may be empty)
    };

    using DiagnosticHandler = std::function<void(const Diagnostic&)>;

    /// Send the library's reports to @p handler from now on, or — when it is
    /// empty — to stderr again (printDiagnostic()).  For the whole process.
    /// Returns the one it replaces (empty for the default).
    ///
    /// The handler runs on whichever thread makes the report (a publishing
    /// thread, the node's IO thread, a discovery thread), so it must be
    /// thread-safe; it should not block for long, nor stop or destroy
    /// endpoints, nodes or executors.  A report made from inside the handler
    /// goes to stderr.  On return no thread is still inside the handler that
    /// was replaced (except the caller, when it is that handler calling).
    LUX_COMMUNICATION_PUBLIC DiagnosticHandler setDiagnosticHandler(DiagnosticHandler handler);

    /// What the default does: one line on stderr,
    /// "[lux::communication] warning: <node>, <topic>: <message> (<detail>)".
    LUX_COMMUNICATION_PUBLIC void printDiagnostic(const Diagnostic& diagnostic) noexcept;

    /// The severity and text that go with @p code.
    LUX_COMMUNICATION_PUBLIC Severity         severityOf(DiagnosticCode code) noexcept;
    LUX_COMMUNICATION_PUBLIC std::string_view messageOf(DiagnosticCode code) noexcept;

    /// The code's name ("SubscriberStalled"), for logs.
    LUX_COMMUNICATION_PUBLIC std::string_view toString(DiagnosticCode code) noexcept;
} // namespace lux::communication
