#pragma once
#include <cstdint>
#include <functional>
#include <vector>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/QoS.hpp>
#include <lux/communication/Reach.hpp>

namespace lux::communication
{
    /// Options when creating a Subscriber (Node::createSubscriber()).
    struct SubscriberOptions
    {
        /// Upper bound on how far this subscriber reaches; the effective reach is
        /// the smaller of this and the node's.  The default adds no restriction.
        Reach reach = Reach::Network;

        /// Which of the message's encodings this endpoint accepts from other
        /// processes, in this order of preference.  Empty: all the process has
        /// for the message — the type's own first, then those of the registered
        /// wire formats.  An endpoint connects only to those that share one with it.
        std::vector<codec::Format> encodings;

        /// What it keeps of the queued messages (keep_last, lifespan), and the deadline.
        SubscriberQoS qos{};

        /// Called when messages from a publisher in another process turn
        /// out to be missing: @p lost is how many were found missing just
        /// now (Subscriber::lostMessageCount() has them all).  Runs on the
        /// node's IO thread; keep it short.  (The node's other subscribers of the
        /// topic wait for it: they share the channel it is called from.)
        ///
        /// A message counts as missing when one the same publisher sent
        /// after it arrives first — through shared memory at once; over the
        /// network, where frames may overtake each other, once it has not
        /// turned up 50 ms after that, or after 64 later ones.  So what is
        /// missing at the very end of a stream is never counted, and one
        /// that turns up late is not counted.  What the publisher sent while
        /// it was not connected to this subscriber (a broken connection, a
        /// publisher discovery lost for a while) is missing.  What the
        /// subscriber drops itself (keep_last, lifespan, the filter) is
        /// not.
        std::function<void(uint64_t lost)> on_message_lost;
    };
} // namespace lux::communication
