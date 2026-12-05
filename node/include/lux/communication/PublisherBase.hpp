#pragma once
/// PublisherBase — everything about a publisher that does not depend on the
/// message type: its place in the node and the topic, and the whole path to
/// subscribers in other processes and on other machines (discovery, shared
/// memory, sockets).  Publisher<T> adds the typed publish() on top.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <mutex>
#include <string>
#include <vector>

#include <lux/communication/PublisherOptions.hpp>
#include <lux/communication/detail/NoId.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication
{
    class Node;
    class SubscriberBase;
    class TopicBase;
    using TopicSptr = std::shared_ptr<TopicBase>;
    namespace detail
    {
        /// A block of a publisher's shared-memory data pool, lent out to be
        /// filled in place (see LoanedMessage).  Holds one reference on the
        /// block, given back when it goes (or by release()).  Empty when
        /// `pool` is null.
        struct LUX_COMMUNICATION_PUBLIC PoolLoan
        {
            std::shared_ptr<void> pool;   ///< keeps the pool mapped
            void*    payload     = nullptr;
            uint64_t pool_offset = 0;     ///< where the payload lies in the pool

            PoolLoan() = default;
            PoolLoan(std::shared_ptr<void> pool_, void* payload_, uint64_t pool_offset_) noexcept
                : pool(std::move(pool_)), payload(payload_), pool_offset(pool_offset_)
            {
            }
            PoolLoan(PoolLoan&& o) noexcept
                : pool(std::move(o.pool)), payload(std::exchange(o.payload, nullptr)), pool_offset(o.pool_offset)
            {
            }
            PoolLoan& operator=(PoolLoan&& o) noexcept
            {
                if (this != &o)
                {
                    release();
                    pool = std::move(o.pool);
                    payload = std::exchange(o.payload, nullptr);
                    pool_offset = o.pool_offset;
                }
                return *this;
            }
            PoolLoan(const PoolLoan&)            = delete;
            PoolLoan& operator=(const PoolLoan&) = delete;
            ~PoolLoan() { release(); }

            explicit operator bool() const noexcept { return pool != nullptr; }

            /// Give back the loan's reference on the block.  The loan becomes
            /// empty.
            void release() noexcept;
        };
    }

    class LUX_COMMUNICATION_PUBLIC PublisherBase
    {
        friend class Node;

    public:
        /// A handle may outlive its node: the node has stopped the publisher
        /// by then, and nothing here reaches for it any more.
        virtual ~PublisherBase();

        PublisherBase(const PublisherBase&)            = delete;
        PublisherBase& operator=(const PublisherBase&) = delete;

        /// Take the publisher out of service, for good.  publish() does
        /// nothing from here on, subscribers in other processes are told that
        /// it is gone, and on return no publish() is still sending to them.
        /// (One that was handing its message to subscribers of this process
        /// when stop() was called finishes doing so, which involves nothing
        /// of this publisher's node.)
        ///
        /// The node calls this when it stops or is destroyed.  Callable from
        /// any thread, also while others publish, any number of times.
        void stop();

        const std::string& topicName() const { return topic_name_; }

        // ── Who is listening ──
        //
        // Snapshots: subscribers come and go.  For looking — whether there
        // is any point in preparing an expensive message, why nothing
        // arrives somewhere — not for deciding when to publish: a publisher
        // does not wait for its subscribers.

        /// Subscribers in this process.  They are on the topic the moment
        /// they are created, and get the message itself.
        size_t intraProcessSubscriberCount() const;

        /// Subscribers in other processes, on this machine and on others,
        /// that this publisher has found and has a way to.  Finding them
        /// takes a moment after either side starts (up to a second or two
        /// across machines); what is published before that does not reach
        /// them.
        size_t interProcessSubscriberCount() const;

        /// Both together.
        size_t subscriberCount() const { return intraProcessSubscriberCount() + interProcessSubscriberCount(); }

    protected:
        /// @p codecs: every encoding the message type has (see
        /// detail/Codecs.hpp); which of them the publisher offers
        /// is for @p opts to say.
        PublisherBase(Node* node, TopicSptr topic, const std::string& topic_name,
                      detail::MessageType type, std::vector<codec::Codec> codecs,
                      const PublisherOptions& opts);

        /// Announce the publisher to other processes and make it known to its
        /// node, which from then on may stop it from another thread.  The last
        /// thing a derived constructor does.
        void start();

        /// stop(), leave the node, and wait for whoever is visiting this
        /// publisher through it.  The one thing a derived destructor does,
        /// and it does it first.
        void retire();

        bool stopped() const noexcept { return stopped_.load(std::memory_order_acquire); }

        /// One pass over the subscribers of the topic in this process.  For
        /// as long as it exists the list it gives stays valid, and so do the
        /// subscribers on it.
        ///
        /// Not to be held across anything that waits for a subscriber of the
        /// same topic to leave (it waits for this), nor opened inside another
        /// Walk of the same topic.
        class LUX_COMMUNICATION_PUBLIC Walk
        {
        public:
            /// Waits only while a subscriber is being taken off the list.
            explicit Walk(PublisherBase& pub);
            ~Walk();

            Walk(const Walk&)            = delete;
            Walk& operator=(const Walk&) = delete;

            size_t          size() const noexcept { return size_; }
            SubscriberBase* operator[](size_t i) const noexcept { return list_[i]; }

        private:
            PublisherBase&         pub_;
            SubscriberBase* const* list_;
            size_t                 size_;
        };
        Walk walkSubscribers() { return Walk(*this); }

        // ── Subscribers in other processes and on other machines ──

        /// Whether any is connected.  Cheap: publish() asks every time,
        /// before it works out anything about the message's wire form.
        bool hasRemotePeers() const noexcept
        {
            return shm_peer_count_.load(std::memory_order_relaxed) != 0 ||
                   net_peer_count_.load(std::memory_order_relaxed) != 0 ||
                   tcp_connections_.load(std::memory_order_relaxed) != 0;
        }

        /// Send @p msg (an object of the publisher's message type) to every
        /// such subscriber, each in the encoding settled with it.
        /// @p loaned is the message's block when it lies in our data pool.
        void sendRemote(const void* msg, const detail::PoolLoan* loaned = nullptr);

        /// A block of the data pool for a message of @p size bytes — when a
        /// subscriber in another process would read it from there, which is
        /// the copy a loan exists to save.  Empty otherwise.
        detail::PoolLoan allocateLoan(size_t size, size_t alignment);

        /// Whether @p loan is a block of this publisher's pool (and not of
        /// another publisher's, whose subscribers ours are not).
        bool ownsLoan(const detail::PoolLoan& loan) const noexcept;

    private:
        struct Remote; // discovery, rings, data pool, sockets

        void pin() { pins_.fetch_add(1, std::memory_order_acq_rel); }
        void unpin();

        Node*       node_; ///< null once the node is gone
        TopicSptr   topic_;
        std::string topic_name_;
        size_t      id_in_node_{detail::kNoId};

        std::atomic<uint32_t> pins_{0}; ///< visitors that hold this publisher right now

        std::mutex        stop_mutex_; ///< a second stop() returns when the first is done
        std::atomic<bool> stopped_{false};

        /// Subscribers in other processes on this machine, and on other
        /// machines (not the channels to their nodes: the subscribers).
        /// Kept here, not in Remote, because publish() reads them every time.
        std::atomic<uint32_t> shm_peer_count_{0};
        std::atomic<uint32_t> net_peer_count_{0};
        /// Nodes connected to the TCP listener.  A node may connect before
        /// discovery has told us of its subscribers (multicast is slow on
        /// some networks): it is sent to all the same, and not counted.
        std::atomic<uint32_t> tcp_connections_{0};

        std::unique_ptr<Remote> remote_; ///< null when the publisher stays within this process

        /// Threads of ours inside walkSubscribers() right now.  Written on
        /// every publish(), so on a cache line no other publisher writes.
        alignas(64) std::atomic<uint32_t> walking_{0};
    };
}
