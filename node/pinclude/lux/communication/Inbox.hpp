#pragma once
/// Inbox — the way messages from other processes and machines reach the
/// subscribers of one node.
///
/// A publisher elsewhere has one channel to a node for each encoding and
/// transport its subscribers there take (see discovery::ReceiverId): one
/// ring, one TCP connection, one copy of each datagram, however many
/// subscribers of the node share it.  The node's InboxTable holds what is the
/// node's alone — the datagram socket, the IO thread's poller — and an Inbox
/// per topic and message type; an Inbox holds the channels (Links) of that
/// topic, and which of its subscribers each one is for (its members).
///
/// Each subscriber still announces itself, and hears of the publishers on its
/// own (its reach and its encodings are its own): its discovery binding tells
/// the Inbox which publisher it is to get messages from, and over what, and
/// the Inbox joins it to that publisher's Link, opening the Link if it is the
/// first.  A frame that arrives on a Link is read once and handed to every
/// member (Subscriber<T>::deliverShared()).
///
/// Threads.  Everything an Inbox holds is guarded by its mutex: the IO thread
/// holds it while it reads a Link and delivers what it read; a discovery
/// thread while it joins or leaves; a subscriber's stop() while it leaves for
/// good — after which nothing is delivered to it.  A connection being closed
/// is taken out under the mutex and closed outside it (its socket comes off
/// the reactor, which may be waiting for the mutex).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <lux/communication/Report.hpp>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/detail/FramePool.hpp>
#include <lux/communication/discovery/TopicEndpoint.hpp>
#include <lux/communication/platform/Ipv4.hpp>
#include <lux/communication/transport/FrameHeader.hpp>

namespace lux::communication
{
    class Node;
    class SubscriberBase;
    namespace transport
    {
        class ShmRingReader;
        class ShmDataPool;
        class TcpTransportReader;
        class UdpTransportReader;
    }
}

namespace lux::communication::detail
{
    class InboxTable;

    class Inbox
    {
    public:
        Inbox(Node& node, std::string topic, uint64_t type_hash);
        ~Inbox();

        Inbox(const Inbox&)            = delete;
        Inbox& operator=(const Inbox&) = delete;

        uint64_t topicHash() const { return topic_hash_; }

        /// What the members' frames are kept in until their executors read
        /// them; each member holds it as long as its queue may hold them.
        const std::shared_ptr<FramePool>& frames() const { return frames_; }

        // ── From a subscriber (any thread) ──

        /// @p sub is a subscriber of the node on the topic, accepting
        /// @p codecs; @p networked: it reaches other machines.  Before it
        /// announces itself.
        void attach(SubscriberBase& sub, std::vector<codec::Codec> codecs, bool networked);

        /// @p sub gets the messages of @p pub from now on, through shared
        /// memory, in @p codec.
        void shmFound(SubscriberBase& sub, const discovery::TopicEndpoint& pub, const codec::Codec& codec);
        /// ... over the network.  @p at: the publisher's TCP listener, if it has one.
        void netFound(SubscriberBase& sub, const discovery::TopicEndpoint& pub, const codec::Codec& codec,
                      std::optional<platform::Ipv4Endpoint> at);
        /// @p sub gets nothing more from @p pub over that transport.
        void lost(SubscriberBase& sub, const discovery::TopicEndpoint& pub, bool shm);

        /// @p sub leaves for good (attach() undone).  On return nothing is
        /// delivered to it any more.  Not on the IO thread.
        void leave(SubscriberBase& sub);

        // ── On the IO thread ──

        /// Read what the rings hold.  @p all_wake: cleared when a ring's
        /// writer cannot wake the thread.  Returns whether anything was read.
        bool pollRings(bool& all_wake);
        /// Carry the connections that are being made a step forward, and
        /// count what has gone missing for long enough.  Returns how long
        /// until it wants to look again.
        std::chrono::microseconds pollConnections(std::chrono::steady_clock::time_point now);
        /// A datagram on the node's socket for this topic; false when it is
        /// for none of the Links here.
        bool onDatagram(const transport::FrameHeader& hdr, const void* payload, uint32_t size);

    private:
        struct Member
        {
            SubscriberBase* sub;
            /// The highest number heard on the Link when it joined: what
            /// went missing up to there is not its loss.  Unset while the
            /// Link had heard nothing.
            std::optional<uint32_t> since;
        };

        /// Numbers of the publisher that a later one arrived before, over
        /// the network: missing for now.  Datagrams overtake each other, and
        /// a publisher's datagrams and its TCP frames overtake each other.
        struct Gap
        {
            uint32_t first;
            uint32_t last;
            uint64_t since_ns; ///< when the later one arrived
        };

        /// One channel from one publisher, in one encoding, over one transport.
        struct Link
        {
            discovery::EndpointId pub;         ///< not known yet when a datagram made it (onDatagram())
            uint64_t              pub_tag = 0; ///< pub.tag(): FrameHeader::publisher
            bool                  shm     = true;
            codec::Codec          codec;
            std::string           hostname; ///< for messages

            std::vector<Member>          members;
            std::vector<SubscriberBase*> subs; ///< the same, as deliverShared() takes them

            // The publisher's numbering (FrameHeader::sequence), as heard here.
            bool             heard = false;
            uint32_t         last  = 0;  ///< the highest heard
            /// Made by a datagram, and discovery has not said whose yet
            /// (onDatagram()); heard_ns is when the last one came.  One that
            /// stays so, and silent for kUnknownPublisherIdleNs, goes.
            bool             unknown  = false;
            uint64_t         heard_ns = 0;
            std::vector<Gap> gaps;       ///< in the order of their numbers (network only)

            WarnOnce unknown_encoding; ///< UnknownEncodingReceived, once

            // Shared memory.
            std::unique_ptr<transport::ShmRingReader> reader;
            std::unique_ptr<transport::ShmDataPool>   pool;
            bool                                      pool_failed = false; ///< reported once

            // Network: our connection to the publisher's listener, made on the
            // IO thread a step at a time (pollConnections()); tried again for
            // as long as discovery says the publisher is there.
            std::unique_ptr<transport::TcpTransportReader> tcp;
            bool                                  on_reactor = false;
            bool                                  closed     = false; ///< taken out: a reactor callback does nothing
            WarnOnce                              connect_failed;
            std::chrono::steady_clock::time_point retry_at{};
            std::chrono::milliseconds             retry_after{kFirstRetry};

            Link();
            ~Link();
        };
        using LinkPtr = std::unique_ptr<Link>;

        static constexpr std::chrono::milliseconds kFirstRetry{500};
        static constexpr std::chrono::milliseconds kLongestRetry{8000};
        /// How often the IO thread looks at a connection that is being made.
        static constexpr std::chrono::microseconds kConnectPollPeriod{2000};

        /// How long a Link of a publisher discovery never told us of is kept
        /// after its last datagram.  Discovery takes a moment, or a few
        /// seconds where multicast is patchy; a publisher still unknown after
        /// this long, and silent, has gone — or was never one of ours.
        static constexpr uint64_t kUnknownPublisherIdleNs = 10'000'000'000ull;

        /// A gap is lost once it has waited this long ...
        static constexpr uint64_t kGapWaitNs = 50'000'000;
        /// ... or this many numbers have come after it ...
        static constexpr uint32_t kGapWindow = 64;
        /// ... or a Link has more gaps than this, the oldest first.
        static constexpr size_t kMaxGaps = 64;

        /// The Link from @p pub in @p codec over that transport, made when
        /// there is none; @p sub a member of it.  With mutex_ held.
        Link& join(SubscriberBase& sub, const discovery::TopicEndpoint& pub, const codec::Codec& codec, bool shm);
        /// Take @p link out of links_ and close what can be closed under the
        /// mutex; the rest, after it, is finish()'s.  With mutex_ held.
        LinkPtr takeOut(Link& link);
        /// Take @p sub off the Links @p which says, closing those left
        /// without members into @p gone.  With mutex_ held.
        template <typename Which>
        void drop(SubscriberBase& sub, Which&& which, std::vector<LinkPtr>& gone);
        /// Close what was taken out.  Without mutex_.
        void finish(std::vector<LinkPtr>& gone);

        /// Open the ring the publisher made for this node.  Null when there
        /// is none to read from (yet).
        std::unique_ptr<transport::ShmRingReader> openRing(const Link& link);
        /// Deliver everything in @p link's ring; returns how many frames.
        size_t drain(Link& link);
        void ensurePool(Link& link);
        /// Have the reactor read @p link's connection.
        void watch(Link& link);

        /// Hand a frame to the members.  @p ordered: it came by a way that
        /// keeps the publisher's frames in order (a ring).
        void deliver(Link& link, const transport::FrameHeader& hdr, const void* bytes, size_t size, bool ordered);
        /// Count the messages @p hdr's number says never arrived.
        void noteSequence(Link& link, const transport::FrameHeader& hdr, bool ordered);
        /// A late frame: take @p seq out of @p link's gaps, if it is in one.
        static void fillGap(Link& link, uint32_t seq);
        /// Count the gaps of @p link that will not be filled.  @p now_ns 0:
        /// do not look at their age.
        void settleGaps(Link& link, uint64_t now_ns);
        /// [first, last] went missing: tell the members that were there.
        static void lose(Link& link, uint32_t first, uint32_t last);

        About about() const { return {node_name_, topic_name_}; }

        Node&             node_;
        const std::string node_name_;
        const std::string topic_name_;
        const uint64_t    topic_hash_;
        const uint64_t    type_hash_;
        const size_t      domain_id_;
        const uint64_t    receiver_tag_; ///< discovery::ReceiverId of the node, as the TCP handshake names it

        const std::shared_ptr<FramePool> frames_;

        /// A subscriber of the node on the topic (attach()).
        struct Attached
        {
            SubscriberBase*           sub;
            std::vector<codec::Codec> codecs;
            bool                      networked;
        };

        std::mutex            mutex_;
        std::vector<LinkPtr>  links_;
        std::vector<Attached> attached_;
    };

    /// A node's inboxes, and what they share.
    class InboxTable
    {
    public:
        explicit InboxTable(Node& node);
        /// After every subscriber of the node has left; before the node's IO
        /// thread and reactor go.
        ~InboxTable();

        InboxTable(const InboxTable&)            = delete;
        InboxTable& operator=(const InboxTable&) = delete;

        /// The inbox of @p topic and the message type @p type_hash, made
        /// when there is none; it lives as long as somebody holds it.
        std::shared_ptr<Inbox> inbox(const std::string& topic, uint64_t type_hash);

        /// An inbox nobody holds any more is let go of by the IO thread.
        void released();

        /// The node's datagram socket, opened on first call; its port, to
        /// announce, or 0 when it cannot be opened (said once, about @p about).
        uint16_t udpPort(About about);

    private:
        /// The IO thread's round: every inbox's rings and connections.
        std::chrono::microseconds poll();
        /// A datagram arrived.
        void onDatagram(const transport::FrameHeader& hdr, const void* payload, uint32_t size);
        /// Bring cache_ up to date with inboxes_.  On the IO thread.
        void refresh();

        Node& node_;

        std::mutex mutex_;
        struct Key
        {
            uint64_t topic_hash;
            uint64_t type_hash;
            bool     operator==(const Key&) const = default;
        };
        struct KeyHash
        {
            size_t operator()(const Key& k) const noexcept
            {
                return static_cast<size_t>(k.topic_hash ^ (k.type_hash * 0x9E3779B97F4A7C15ull));
            }
        };
        std::unordered_map<Key, std::weak_ptr<Inbox>, KeyHash> inboxes_; ///< mutex_
        std::atomic<uint64_t> version_{0};                              ///< of inboxes_; changed with mutex_ held
        uint64_t poller_  = 0;                                          ///< mutex_

        // The IO thread's own.
        std::vector<std::shared_ptr<Inbox>> cache_;
        uint64_t                            cache_version_ = ~0ull;
        std::chrono::steady_clock::time_point next_gc_{};

        // The datagram socket (mutex_ to open; the IO thread reads it).
        std::unique_ptr<transport::UdpTransportReader> udp_;
        bool                                           udp_tried_ = false; ///< mutex_
        std::atomic<bool>                              udp_registered_{false}; ///< udp_ is set and on the reactor
    };
}
