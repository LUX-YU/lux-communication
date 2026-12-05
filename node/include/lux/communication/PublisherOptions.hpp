#pragma once
#include <cstdint>
#include <vector>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/QoS.hpp>
#include <lux/communication/Reach.hpp>

namespace lux::communication
{
    /// Options when creating a Publisher (Node::createPublisher()).
    struct PublisherOptions
    {
        /// Upper bound on how far this publisher reaches; the effective reach is
        /// the smaller of this and the node's.  The default adds no restriction.
        Reach reach = Reach::Network;

        /// Which of the message's encodings this endpoint offers to other
        /// processes, in this order.  Empty: all the process has for the
        /// message — the type's own first, then those of the registered wire
        /// formats.  An endpoint connects only to those that share one with it.
        std::vector<codec::Format> encodings;

        /// Reliability, how long a Reliable publish() waits, the bandwidth limit.
        PublisherQoS qos{};

        /// To subscribers in other processes of this machine (Reach::Machine).
        struct SharedMemory
        {
            /// The ring each subscribing node reads this publisher's messages
            /// from: this many slots of this many bytes.  A message that fits a
            /// slot is copied into it; a larger one goes into the data pool and
            /// the slot only points to it.
            uint32_t ring_slot_count = 16;
            uint32_t ring_slot_size  = 1024 * 1024;      // 1 MiB
            /// The data pool for messages larger than a slot, shared by all the
            /// publisher's subscribers on this machine (one copy, however many).
            uint64_t pool_size       = 64 * 1024 * 1024; // 64 MiB
            /// Ask for huge pages for the data pool.  Taken when the system has
            /// them to give; standard pages otherwise.
            bool     huge_pages      = false;
        };
        SharedMemory shm;

        /// To subscribers on other machines (Reach::Network).
        struct Network
        {
            /// Messages of at least this size go over TCP instead of UDP (a
            /// Reliable publisher sends every message over TCP).
            uint32_t large_message_threshold = 64 * 1024;
            /// The TCP port subscribers on other machines connect to.  0 = any
            /// free port; the one in use is announced either way.
            uint16_t tcp_port = 0;
        };
        Network network;
    };
} // namespace lux::communication
