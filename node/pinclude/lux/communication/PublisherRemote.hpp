#pragma once
/// PublisherBase::Remote — a publisher's way to subscribers outside its
/// process: discovery, the rings and the data pool for the nodes on this
/// machine, the TCP listener and the datagram writers for those on others.
///
/// Defined here, not in PublisherBase.cpp, because its parts are implemented
/// in three files: PublisherBase.cpp (announcing, connecting, and send(),
/// which numbers a message and hands it to both ways), PublisherShm.cpp
/// (shared memory) and PublisherNet.cpp (network).

#include <lux/communication/PublisherBase.hpp>
#include <lux/communication/detail/EventCount.hpp>
#include <lux/communication/detail/TopicBase.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <algorithm>
#include <array>
#include <optional>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include <lux/communication/Report.hpp>
#include <lux/communication/Domain.hpp>
#include <lux/communication/detail/Hash.hpp>
#include <lux/communication/IoThread.hpp>
#include <lux/communication/NodeImpl.hpp>
#include <lux/communication/TokenBucket.hpp>
#include <lux/communication/DiscoveryBinding.hpp>
#include <lux/communication/discovery/DiscoveryService.hpp>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/transport/IoReactor.hpp>
#include <lux/communication/transport/ShmDataPool.hpp>
#include <lux/communication/transport/ShmNames.hpp>
#include <lux/communication/transport/ShmRingWriter.hpp>
#include <lux/communication/transport/TcpTransportWriter.hpp>
#include <lux/communication/transport/UdpTransportWriter.hpp>

namespace lux::communication
{
    using PoolBlock = transport::ShmDataPool::AllocResult;

    // ═══════════════════════════════════════════════════════════════════
    //  Remote: the way to subscribers outside this process
    // ═══════════════════════════════════════════════════════════════════

    struct PublisherBase::Remote final : detail::DiscoveryBinding
    {
        /// @p codecs: what the publisher offers, in its order of preference.
        Remote(PublisherBase& self, Node& node, detail::MessageType type,
               std::vector<codec::Codec> codecs, const PublisherOptions& opts, Reach reach);

        /// Announce, listen, and connect to the subscribers already known.
        void connect();

        /// The reverse, for good.  On return nothing here uses the node, and
        /// no send() is sending: one that is still measuring its message, or
        /// comes later, finds closing_ set and sends nothing.
        void disconnect();

        void send(const void* msg, const detail::PoolLoan* loaned);

        detail::PoolLoan allocateLoan(uint32_t size);

        bool owns(const detail::PoolLoan& loan) const noexcept
        {
            return loan.pool && loan.pool.get() == data_pool_.get();
        }

    private:
        /// The channel to one node in another process on this machine: the
        /// ring that feeds its subscribers that take one encoding.  Shared: a
        /// send() may still be writing to it when discovery says the last of
        /// them has gone.
        struct ShmPeer
        {
            discovery::ReceiverId receiver;
            uint8_t codec; ///< index into codecs_: the encoding settled with them
            /// The subscribers it is for (shm_peers_mutex_): the channel
            /// stays as long as one of them does.
            std::vector<discovery::EndpointId> members;
            std::unique_ptr<transport::ShmRingWriter> writer;
            /// The data pool its ring carries references into, once it has.
            std::shared_ptr<transport::ShmDataPool> pool;

            /// Taken off the list (discovery says it went): a send() still
            /// holding it stops waiting for it.
            std::atomic<bool> left{false};

            // Written by send() only (shm_send_mutex_).
            bool stalled = false;      ///< Reliable: given up waiting for; skipped until it has room
            detail::WarnOnce stall;    ///< SubscriberStalled, again after it had room
            bool gone = false;         ///< its process has ended; what it held is given back

            ShmPeer(const discovery::ReceiverId& r, uint8_t c, std::unique_ptr<transport::ShmRingWriter> w)
                : receiver(r), codec(c), writer(std::move(w)) {}
            ShmPeer(const ShmPeer&) = delete;
            ShmPeer& operator=(const ShmPeer&) = delete;
            /// A reader whose process ended will not read what is left in
            /// its ring: the pool references in there are given back.
            ~ShmPeer();

            /// Its process has ended: give back the references it never
            /// took, once.
            void giveUp();
        };
        using ShmPeerPtr = std::shared_ptr<ShmPeer>;

        /// The channel to one node on another machine (or reached over the
        /// network): where the datagrams for its subscribers that take one
        /// encoding go, one copy for all of them.  (Its TCP connection, made
        /// by the node, is the listener's business.)  What send() sees of it
        /// does not change: a channel that gains a datagram address is
        /// replaced.
        struct NetPeer
        {
            discovery::ReceiverId receiver;
            uint8_t codec; ///< index into codecs_: the encoding settled with them
            /// Null when they have no datagram socket: they get what goes
            /// by TCP (large messages; a Reliable publisher's, all), and not
            /// the small messages of a BestEffort publisher.
            std::unique_ptr<transport::UdpTransportWriter> udp;
            /// The subscribers it is for (net_peers_mutex_).
            std::vector<discovery::EndpointId> members;
        };

        // DiscoveryBinding: a subscriber joins the channel to its node — a
        // ring, or a datagram writer, made for the first one.  (The TCP
        // connection the node makes is the listener's business.)
        void shmPeerFound(const discovery::TopicEndpoint& peer, codec::EncodingId encoding) override;
        void netPeerFound(const discovery::TopicEndpoint& peer, codec::EncodingId encoding,
                          std::optional<platform::Ipv4Endpoint> at) override;
        void shmPeerLost(const discovery::TopicEndpoint& peer) override;
        void netPeerLost(const discovery::TopicEndpoint& peer) override;

        /// Which of codecs_ writes @p encoding (one of ours).
        uint8_t codecIndex(codec::EncodingId encoding) const;
        /// "process 1234, node 2", for reports.
        static std::string describe(const ShmPeer& peer);
        /// The peers changed: bring the counts and the encodings in use up
        /// to date.  With the list's mutex held.
        void shmPeersChanged();
        void netPeersChanged();

        /// Open the TCP listener subscribers on other machines connect to.
        /// Returns its port, to announce; 0 when there is none.
        uint16_t listen();
        /// On the IO thread; returns when to come back (see PollFn).
        std::chrono::microseconds heartbeat();

        /// The subscribers on this machine as send() sees them: send_peers_,
        /// brought up to date first if the list has changed since.
        /// (shm_send_mutex_)
        const std::vector<ShmPeerPtr>& sendPeers();
        /// Copy the list into send_peers_.  What it held is let go of here,
        /// outside the list's mutex: for a subscriber that has left, that may
        /// close its ring.  (shm_send_mutex_)
        void refreshSendPeers();
        /// The list changed while a send() may have been under way: bring
        /// send_peers_ up to date unless one is under way now — that one does
        /// it before it lets go of shm_send_mutex_.  So a subscriber that has
        /// left is let go of as soon as no send() is using it.
        void syncSendPeers();

        // SHM.  All called with shm_send_mutex_ held, on @p peers.
        //
        // Each takes the index of a codec and deals with the subscribers
        // that take that encoding; @p hdr names it, and @p wire_size is the
        // message's size in it.
        void sendShm(const std::vector<ShmPeerPtr>& peers, const void* msg, const transport::FrameHeader& hdr,
                     uint32_t wire_size, uint8_t codec, const PoolBlock* loaned);
        /// The message bytes, written into each of those subscribers' ring slots.
        void sendShmInline(const std::vector<ShmPeerPtr>& peers, const void* msg,
                           const transport::FrameHeader& hdr, uint32_t wire_size, uint8_t codec);
        /// A reference to @p block (which holds the bytes) in each of their ring slots.
        void sendShmPooled(const std::vector<ShmPeerPtr>& peers, const transport::FrameHeader& hdr,
                           uint32_t wire_size, const PoolBlock& block, uint8_t codec);
        /// The next slot of @p peer's ring.  A Reliable publisher waits for
        /// room as long as the subscriber's process is there, up to
        /// max_blocking_time.  Null when there is none: the ring stayed full
        /// (the subscriber is then skipped until it has room), or the
        /// subscriber's process has ended.
        void* acquireSlot(ShmPeer& peer);
        /// A block of the data pool with one reference, ours.  A Reliable
        /// publisher waits for room the same way, giving back what readers
        /// whose process ended held.  No payload when the pool stays full.
        PoolBlock acquireBlock(const std::vector<ShmPeerPtr>& peers, uint32_t size);
        /// Take the subscribers whose process has ended off the list.
        void letGoOfGone(const std::vector<ShmPeerPtr>& peers);
        void ensureDataPool();

        // Net.  Called with net_send_mutex_ held.  For the subscribers that
        // take the encoding of codecs_[codec]; a Reliable one is waited for
        // until @p deadline.
        void sendNet(const void* msg, const transport::FrameHeader& hdr, uint32_t wire_size,
                     uint8_t codec, std::chrono::steady_clock::time_point deadline);

        PublisherBase&       self_;
        const PublisherOptions opts_;
        const bool           reliable_;

        /// The one whose bytes are the object itself, or -1: what a loaned
        /// message is sent in without being copied.
        int in_place_codec_ = -1;

        /// Bit i set: a subscriber on that path takes the encoding of
        /// codecs_[i].  Read by every send(), before it measures anything.
        std::atomic<uint8_t> shm_in_use_{0};
        std::atomic<uint8_t> net_in_use_{0};
        detail::WarnOnce unencodable_; ///< MessageUnencodable, once

        /// The most serialized bytes that fit a ring slot behind the frame header.
        uint32_t max_inline_size_ = 0;

        /// FrameHeader::publisher of what we send (set once announced), and
        /// FrameHeader::sequence of the next message.
        uint64_t              publisher_tag_ = 0;
        std::atomic<uint32_t> next_sequence_{0};

        /// One writer at a time for the rings and the data pool, waits for
        /// room included.
        std::mutex shm_send_mutex_;
        /// Reliable: until when the send() under way waits for room — one
        /// deadline for the whole publish, whoever it waits for.  (shm_send_mutex_)
        std::chrono::steady_clock::time_point shm_deadline_{};
        /// The list of subscribers on this machine.  Never held for long:
        /// discovery takes it, and must not wait for a send() that waits.
        std::mutex              shm_peers_mutex_;
        std::vector<ShmPeerPtr> shm_peers_;
        /// Counts the changes to shm_peers_ (made with its mutex held).
        std::atomic<uint64_t> shm_peers_version_{0};

        /// What send() sends to: shm_peers_ as of send_peers_version_.  Its
        /// own copy, so that a message costs neither the list's mutex nor a
        /// copy of the list.  (shm_send_mutex_; the version is read outside it)
        std::vector<ShmPeerPtr> send_peers_;
        std::atomic<uint64_t>   send_peers_version_{0};

        /// Created on first need.  Shared with outstanding loans, which may
        /// be given back after the publisher is gone.
        std::shared_ptr<transport::ShmDataPool> data_pool_;
        bool data_pool_failed_ = false; ///< create() failed once; do not retry per message
        detail::WarnOnce too_large_;    ///< MessageTooLarge, again once the pool had room
        /// Reliable: waiting for room in the pool timed out; until a block is
        /// had again, nobody waits for one.  (shm_send_mutex_)
        bool pool_stalled_ = false;
        detail::WarnOnce pool_stall_; ///< DataPoolStalled, again once the pool had room

        /// The subscribers on other machines.  Never held for long:
        /// discovery takes it, and must not wait for a send() that waits.
        std::mutex                            net_peers_mutex_;
        std::vector<std::shared_ptr<NetPeer>> net_peers_;
        std::atomic<uint64_t>                 net_peers_version_{0};

        /// One writer at a time on the network, waits for room included.
        std::mutex net_send_mutex_;
        /// Where send() sends datagrams: net_peers_ as of send_net_version_.
        /// (net_send_mutex_)
        std::vector<std::shared_ptr<NetPeer>> send_net_peers_;
        uint64_t                              send_net_version_ = 0;
        /// One listener for all of them.  Set by listen(), gone in
        /// disconnect(); send() uses it under net_send_mutex_.
        std::unique_ptr<transport::TcpTransportWriter> tcp_;
        /// Like net_in_use_, for the nodes connected by TCP: one may connect
        /// before discovery has told us of its subscribers, and takes what
        /// goes by TCP meanwhile.  Kept up to date by heartbeat().
        std::atomic<uint8_t> tcp_in_use_{0};
        uint64_t tcp_seen_generation_ = ~0ull; ///< heartbeat()'s (IO thread)
        bool     tcp_registered_   = false;
        uint64_t heartbeat_poller_ = 0;
        std::chrono::steady_clock::time_point last_ping_{};

        std::unique_ptr<TokenBucket> bandwidth_limiter_; ///< null when unlimited

        /// Set by disconnect().  send() looks at it under shm_send_mutex_ and
        /// under net_send_mutex_, the only places it uses what disconnect()
        /// takes away; disconnect() sets it, then takes both mutexes, so a
        /// send() either finishes first or finds it set.  A send() waiting
        /// for a subscriber sees it too, and stops waiting.
        std::atomic<bool> closing_{false};
    };
}
