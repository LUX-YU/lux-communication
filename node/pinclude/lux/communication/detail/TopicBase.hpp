#pragma once
#include <lux/communication/detail/NoId.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#include <lux/cxx/container/SparseSet.hpp>
#include <lux/communication/detail/Gate.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication
{
    class Domain;
    class PublisherBase;
    class SubscriberBase;

    /// One topic of a Domain: where the publishers and subscribers of one name
    /// and message type meet inside this process.  Shared by its endpoints and
    /// gone with the last of them.
    ///
    /// Publishers walk the list of subscribers on every publish(), from any
    /// number of threads, while subscribers come and go.  The list is
    /// immutable and replaced as a whole; what a publisher pays for walking it
    /// safely is a counter of its own (no cache line shared with other
    /// publishers is written), and a subscriber that leaves waits until the
    /// walks under way are over.
    class LUX_COMMUNICATION_PUBLIC TopicBase
    {
        friend class Domain;
        friend class PublisherBase;
        friend class SubscriberBase;

    public:
        using SubscriberList = std::vector<SubscriberBase*>;

        /// How many of its threads a publisher has inside a Walk right now.
        /// Every publisher owns one, registered with the topic.
        using WalkCount = detail::Gate::Count;

        // (A publisher's pass over the list is PublisherBase::Walk: it goes
        // through gate_ on the publisher's count and reads current_.)

        TopicBase();
        ~TopicBase();

        TopicBase(const TopicBase&)            = delete;
        TopicBase& operator=(const TopicBase&) = delete;

    private:
        // ── For publishers ──
        void addWalker(WalkCount* walking);
        void removeWalker(WalkCount* walking);
        /// How many subscribers in this process the topic has right now.
        size_t subscriberCount();

        // ── For subscribers ──
        void addSubscriber(SubscriberBase* sub);

        /// Returns once @p sub is off the list and no publisher is still
        /// walking a list that has it.
        void removeSubscriber(SubscriberBase* sub);

        /// Returns once every walk that was under way when called is over.
        /// The list itself stays as it is.
        void waitForPublishers();

        // ── The list ──

        /// Keep new walks out and wait for those under way; after this
        /// nobody holds any list.  Call with mutex_ held, and reopen with
        /// gate_.open().
        void closeGateAndDrain();

        /// Put the current set of subscribers in place of the list.  The old
        /// list is deleted when @p nobody_walking, kept until then otherwise.
        /// Call with mutex_ held.
        void replaceList(bool nobody_walking);

        /// Whether no walk that began before now can still be under way.
        /// Call with mutex_ held, after the list was replaced.
        bool noWalkUnderWay() const;


        // Read by every publish(), written only when subscribers come or go:
        // on a cache line of their own, away from the mutex.
        alignas(64) std::atomic<const SubscriberList*> current_;
        detail::Gate                                    gate_; ///< walks go through it (see Walk)

        alignas(64) std::mutex                              mutex_;
        lux::cxx::AutoSparseSet<SubscriberBase*>            subscribers_;
        std::vector<WalkCount*>                             walkers_;
        std::vector<std::unique_ptr<const SubscriberList>> lists_; ///< the current one, and old ones a walk may still hold

    };

    using TopicSptr = std::shared_ptr<TopicBase>;
}
