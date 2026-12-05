#pragma once
/// Quality of service.  Each side has its own:
///
/// - a publisher (PublisherOptions::qos) says what it does for subscribers in
///   other processes that cannot keep up — wait for them, or not — and how
///   fast it may send to them;
/// - a subscriber (SubscriberOptions::qos) says what it keeps of what arrives
///   for its callback, and whether it wants to hear of a silence.
///
/// Neither is announced to the other side, and the two are not matched:
/// a publisher and a subscriber connect whatever each has chosen.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace lux::communication
{
    enum class Reliability : uint8_t
    {
        /// A subscriber in another process that has no room for a message
        /// (its ring full, its connection backed up) does not get it, and a
        /// datagram lost on the way stays lost.  The default.
        BestEffort = 0,

        /// publish() waits for a subscriber in another process that has no
        /// room, up to max_blocking_time; to other machines every message
        /// goes over TCP.
        Reliable = 1,
    };

    /// The publisher's side.  It concerns the subscribers in other
    /// processes: one in the same process is handed every message, and its
    /// own SubscriberQoS decides what it keeps.
    struct PublisherQoS
    {
        Reliability reliability = Reliability::BestEffort;

        /// Reliable only: how long one publish() waits for subscribers in
        /// other processes that have no room for the message — on this
        /// machine a ring, or this publisher's data pool, is full; on
        /// another machine a connection takes nothing.  One deadline for the
        /// whole publish(), however many it waits for.  The wait lasts as
        /// long as a subscriber's process is there (one whose process has
        /// ended is let go of at once), and stop() ends it at once.
        ///
        /// A subscriber that stays full this long is given up.  On this
        /// machine it is skipped, without waiting, until it has room again;
        /// on another machine its connection is closed, and it connects
        /// again.  What it misses meanwhile is lost, and it sees how much
        /// (Subscriber::lostMessageCount(), SubscriberOptions::on_message_lost).
        std::chrono::milliseconds max_blocking_time{5000};

        /// At most this many bytes per second to other processes; 0 = no
        /// limit.  A message counts once, at the size of its largest
        /// encoding, however many subscribers it goes to.  Over the limit,
        /// a Reliable publish() waits; a BestEffort one does not send the
        /// message to other processes.  A message larger than a second's
        /// worth goes once a second's worth has built up, and leaves a debt
        /// that the next ones wait off: the rate holds on average.
        size_t bandwidth_limit = 0;
    };

    /// The subscriber's side: what it keeps of the messages queued for its
    /// callback, from whichever publisher, in this process or another.
    struct SubscriberQoS
    {
        /// Keep at most this many queued messages: when another arrives, the
        /// oldest is dropped.  0 = keep all.
        size_t keep_last = 0;

        /// A message that has waited in this subscriber's queue longer than
        /// this (from its arrival here, not from publish()) is dropped
        /// instead of delivered.  0 = never.
        std::chrono::milliseconds lifespan{0};

        /// When no message has arrived for this long, on_deadline_missed is
        /// called — once per silence, on the node's IO thread; keep it short.
        /// Both are needed: without either there is no watching.
        std::chrono::milliseconds deadline{0};
        std::function<void()>     on_deadline_missed;
    };
} // namespace lux::communication
