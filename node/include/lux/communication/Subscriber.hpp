#pragma once
/// Subscriber<T> — created with Node::createSubscriber<T>(topic_name, callback, ...).
///
/// Messages reach it from publishers in this process (by pointer), in other
/// processes on this machine (shared memory) and on other machines (network);
/// how the latter two get here is the business of SubscriberBase.  This class
/// holds what depends on the message type: the queue the messages wait in
/// until the executor takes them, and the callback.
///
/// The callback takes the message as `const T&` or as `std::shared_ptr<T>`,
/// as it likes.  How the message is kept until then — by value when it is
/// small and trivially copyable, behind a shared_ptr otherwise, see
/// MessageTraits.hpp — is this class's own affair.

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <lux/communication/MessageTraits.hpp>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/detail/FramePool.hpp>
#include <lux/communication/detail/MessageCache.hpp>
#include <lux/communication/message/native.hpp>
#include <lux/communication/detail/Queue.hpp>
#include <lux/communication/SubscriberBase.hpp>
#include <lux/communication/SubscriberOptions.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/detail/EndpointKey.hpp>
#include <lux/communication/platform/PlatformDefs.hpp>
#include <lux/communication/detail/Codecs.hpp>

namespace lux::communication
{
    class Node;

    template <typename T>
    class Publisher;

    template <typename T>
    class Subscriber final : public SubscriberBase
    {
    public:
        /// Decides per message whether it is queued at all (see the constructor).
        using ContentFilter = std::function<bool(const T&)>;

        /// Through Node::createSubscriber() only: nobody else has a key.
        ///
        /// @p filter, when given, runs on the thread that delivers the
        /// message (the publisher's, or the node's IO thread) and decides
        /// whether the message is queued at all.  On the IO thread the node's other
        /// subscribers of the topic wait for it (they share the channel the
        /// message came by): keep it short, and do not stop subscribers in it.
        template <typename Func>
        Subscriber(detail::EndpointKey, const std::string& topic_name, Node& node, Func&& func,
                   CallbackGroup& group, const SubscriberOptions& opts, ContentFilter filter);

        ~Subscriber() override { retire(); }

    private:
        friend class Publisher<T>; // enqueue(), for subscribers in its process

        /// The user's callback as the executor calls it: with the message
        /// in the form it is stored in.
        using Callback = std::function<void(detail::callback_arg_t<T>)>;

        /// The user's callback as a Callback.  One written for the other
        /// form gets it converted — a reference from the pointer for free,
        /// a pointer from a value at the price of one allocation.
        template <typename Func>
        static Callback adapt(Func&& func);

        /// A message waiting for the executor: the message itself, or (from
        /// another process) its bytes, read into it by whoever takes it —
        /// see detail/FramePool.hpp.
        struct ItemCore
        {
            uint64_t seq = 0;          ///< its place in the executor's delivery order; 0 = none yet
            uint64_t queued_ns = 0; ///< when it was queued, for its lifespan (0 when it has none)
            detail::stored_msg_t<T> msg{};
        };
        struct ItemWithBytes : ItemCore
        {
            detail::FrameRef bytes;    ///< set: msg is still to be read from these
        };
        /// Whether a message of this type can be queued as its bytes (see
        /// readsLate()); one that cannot has no room for them in the queue.
        static constexpr bool kQueuesBytes = !SmallValueMessage<T> && std::default_initializable<T>;
        using Item = std::conditional_t<kQueuesBytes, ItemWithBytes, ItemCore>;
        static void dropBytes(Item& item) noexcept
        {
            if constexpr (kQueuesBytes)
                item.bytes.reset();
        }

        /// Queue one message for the executor.  Every path ends here: the
        /// same-process Publisher calls it directly, SHM and network frames
        /// arrive through deliverShared().  Applies the content filter,
        /// numbers the message in the executor's sequence (the order
        /// SeqOrderedExecutor delivers in, wherever the message came from),
        /// applies the KeepLast depth, then wakes the executor.
        void enqueue(detail::stored_msg_t<T> msg);
        /// The part of enqueue() after the filter; @p item has msg or bytes.
        void queue(Item item);

        /// Whether a message from another process is kept as its bytes until
        /// it is taken (see detail/FramePool.hpp): one stored behind a
        /// shared_ptr — a small one stored by value allocates nothing — when
        /// no content filter has to see it before it is queued.
        bool readsLate(size_t size) const
        {
            if constexpr (!kQueuesBytes)
                return false;
            else
                return !content_filter_ && size <= detail::FramePool::kMaxFrame;
        }

        /// Make sure @p item holds the message, reading it from its bytes if
        /// need be.  False when they are not a message.
        static bool read(Item& item);

        // ── SubscriberBase ──
        void deliverShared(const codec::Codec& codec, const void* bytes, size_t size,
                           std::span<SubscriberBase* const> members, detail::FramePool& frames) override;

        /// The encodings a message can arrive in from another process.
        /// None for a type that cannot be made before it is read into.
        static std::vector<codec::Codec> receivable()
        {
            if constexpr (std::default_initializable<T>)
                return detail::codecsOf<T>();
            else
                return {};
        }
        void discardQueued() override;
        size_t take(const Take& how) override;
        size_t drain(std::vector<ExecEntry>& out, size_t max_count) override;
        void unnumberQueued(ExecutorCore& numbered_by) override;

        /// Whether a queued message has outlived qos.lifespan.
        bool expired(const Item& item) const;

        /// After taking from the queue: let the executor come back if more
        /// arrived meanwhile.
        void rearm();

        static void invokeTrampoline(SubscriberBase* obj, std::shared_ptr<void> msg);

        // ── The queue ──
        using queue_t = moodycamel::ConcurrentQueue<Item>;
        bool   pop(Item& out) { return queue_.try_dequeue(out); }
        size_t popBulk(Item* items, size_t max_count) { return queue_.try_dequeue_bulk(drain_token_, items, max_count); }
        void   push(Item item) { queue_.enqueue(std::move(item)); }
        size_t sizeApprox() { return queue_.size_approx(); }

        Callback      callback_;
        ContentFilter content_filter_;
        /// (The frames queued bytes are kept in belong to the pool the base
        /// holds, which goes after the queue.)
        queue_t           queue_;
        /// For popBulk(), i.e. the executor that delivers in sequence order
        /// (one thread).  The queue keeps what each publishing thread put in
        /// apart, and in order only within that; taking from them in turn,
        /// which is what a token does, is what brings the next number up
        /// however long the queue has grown.
        moodycamel::ConsumerToken drain_token_{queue_};

        // From options(), read on every message.
        const uint64_t lifespan_ns_; ///< 0 = messages do not expire
        const size_t   keep_last_;   ///< 0 = keep all

        /// Whether a message read with @p codec may be read into an object
        /// that held another (see detail/MessageCache.hpp): its own bytes,
        /// and a type whose reading sets the whole object.
        static bool readsIntoUsed(const codec::Codec& codec) noexcept
        {
            const codec::Format format = codec.id.format();
            if constexpr (std::is_trivially_copyable_v<T>)
            {
                if (format == codec::Format::Native)
                    return true; // one memcpy of the whole object
            }
            if constexpr (message::native::ReadsIntoUsed<T>)
                return format == codec::Format::Native || format == codec::Format::Custom;
            return false;
        }

        /// The objects messages from other processes were read into, kept to
        /// be read into again (made on the IO thread when first needed).
        std::shared_ptr<detail::MessageCache<T>> cache_;
    };
}

// ═══════════════════════════════════════════════════════════════════
//  Template implementation
// ═══════════════════════════════════════════════════════════════════
#include <lux/communication/Node.hpp>

namespace lux::communication
{
    template <typename T>
    template <typename Func>
    Subscriber<T>::Subscriber(detail::EndpointKey, const std::string& topic_name, Node& node, Func&& func,
                              CallbackGroup& group, const SubscriberOptions& opts,
                              ContentFilter filter)
        : SubscriberBase(&node, &group, node.domain().template createOrGetTopic<T>(topic_name),
                         topic_name, detail::messageType<T>(), receivable(), opts),
          callback_(adapt(std::forward<Func>(func))), content_filter_(std::move(filter)),
          lifespan_ns_(opts.qos.lifespan.count() > 0
                           ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                       opts.qos.lifespan)
                                                       .count())
                           : 0),
          keep_last_(opts.qos.keep_last)
    {
        start();
    }

    template <typename T>
    template <typename Func>
    auto Subscriber<T>::adapt(Func&& func) -> Callback
    {
        using F = std::decay_t<Func>;

        // The reference is tried first, and the pointer only when that does
        // not fit: asking a generic callback (`const auto&`) about a form it
        // was not written for would not answer "no", it would fail to compile.
        if constexpr (std::invocable<F&, const T&>)
        {
            if constexpr (SmallValueMessage<T>) // stored by value: as it is
                return Callback(std::forward<Func>(func));
            else                            // stored behind a shared_ptr: what it points to
                return [f = F(std::forward<Func>(func))](std::shared_ptr<T> msg) mutable { f(std::as_const(*msg)); };
        }
        else
        {
            static_assert(std::invocable<F&, std::shared_ptr<T>>,
                          "a subscriber callback takes the message as `const T&` or as `std::shared_ptr<T>`");
            if constexpr (SmallValueMessage<T>) // stored by value: boxed for this callback
                return [f = F(std::forward<Func>(func))](const T& msg) mutable { f(std::make_shared<T>(msg)); };
            else                            // stored behind a shared_ptr: as it is
                return Callback(std::forward<Func>(func));
        }
    }

    // ── In ───────────────────────────────────────────────────────────

    template <typename T>
    void Subscriber<T>::enqueue(detail::stored_msg_t<T> msg)
    {
        // Filtered before queueing, which saves the executor the trouble.
        if (content_filter_)
        {
            if constexpr (SmallValueMessage<T>)
            {
                if (!content_filter_(msg))
                    return;
            }
            else
            {
                if (!content_filter_(*msg))
                    return;
            }
        }
        Item item;
        item.msg = std::move(msg);
        queue(std::move(item));
    }

    template <typename T>
    void Subscriber<T>::queue(Item item)
    {
        // Numbered here, after the filter and for every path alike:
        // SeqOrderedExecutor delivers in this order and waits for each
        // number, so it must come from our own executor and never be skipped.
        // (A publisher's numbering is no use: it counts messages we are not
        // subscribed to, and started before we joined.)
        item.seq = nextSeq();
        item.queued_ns = lifespan_ns_ ? platform::steadyNowNs() : 0;
        push(std::move(item));

        // KeepLast: the oldest go (approximately — the queue's size is a
        // best effort).  The notifyReady() below is what makes the executor
        // look at the numbers given back here.
        if (keep_last_)
        {
            while (sizeApprox() > keep_last_)
            {
                Item oldest;
                if (!pop(oldest))
                    break;
                giveBackSeq(oldest.seq);
            }
        }

        noteArrival();
        notifyReady();
    }

    template <typename T>
    void Subscriber<T>::deliverShared(const codec::Codec& codec, const void* bytes, size_t size,
                                      std::span<SubscriberBase* const> members, detail::FramePool& frames)
    {
        if constexpr (std::default_initializable<T>)
        {
            // All of them Subscriber<T>: the inbox is for one message type.
            auto member = [&](size_t i) { return static_cast<Subscriber<T>*>(members[i]); };
            const size_t n = members.size();

            // Kept as its bytes, to be read by the thread that takes it —
            // when none of them has to see the message before it is queued.
            if constexpr (kQueuesBytes)
            {
                bool late = true;
                for (size_t i = 0; i < n && late; ++i)
                    late = member(i)->readsLate(size);
                if (late)
                {
                    detail::FrameRef frame = frames.take(bytes, size, codec.read);
                    for (size_t i = 0; i < n; ++i)
                    {
                        Item item;
                        item.bytes = i + 1 < n ? frame.share() : std::move(frame);
                        member(i)->queue(std::move(item));
                    }
                    return;
                }
            }

            // Read once, straight into the form the queues store: a value for
            // small messages, a shared_ptr otherwise — which the members then
            // share, as the subscribers of a publisher in this process do.
            detail::stored_msg_t<T> msg{};
            T* raw;
            if constexpr (SmallValueMessage<T>)
            {
                raw = &msg;
            }
            else
            {
                // Into one read into before, when the encoding sets all of
                // it: its memory and buffers are kept (MessageCache.hpp).
                if (readsIntoUsed(codec))
                {
                    if (!cache_)
                        cache_ = std::make_shared<detail::MessageCache<T>>();
                    msg = cache_->take();
                }
                else
                {
                    msg = std::make_shared<T>();
                }
                raw = msg.get();
            }
            if (!codec.read(raw, bytes, size))
                return;
            for (size_t i = 0; i < n; ++i)
                member(i)->enqueue(i + 1 < n ? detail::stored_msg_t<T>(msg) : std::move(msg));
        }
    }

    // ── Out ──────────────────────────────────────────────────────────

    template <typename T>
    bool Subscriber<T>::expired(const Item& item) const
    {
        return lifespan_ns_ && platform::steadyNowNs() - item.queued_ns > lifespan_ns_;
    }

    template <typename T>
    bool Subscriber<T>::read(Item& item)
    {
        if constexpr (kQueuesBytes)
        {
            if (item.bytes)
            {
                // Allocated here, on the thread that will be done with it.
                auto msg = std::make_shared<T>();
                const bool ok = item.bytes.readInto(msg.get());
                item.bytes.reset();
                if (!ok)
                    return false;
                item.msg = std::move(msg);
            }
        }
        return true;
    }

    template <typename T>
    void Subscriber<T>::rearm()
    {
        clearReady();
        if (sizeApprox() > 0 && !stopped())
            notifyReady();
    }

    template <typename T>
    size_t Subscriber<T>::take(const Take& how)
    {
        // What is queued as the turn begins, at most: a callback that
        // publishes to its own topic does not keep the turn going.
        const size_t most  = std::min(how.most, sizeApprox());
        const bool   timed = how.until != std::chrono::steady_clock::time_point::max();

        bool   rearmed = false;
        size_t ran     = 0;
        Item   item;
        // Not once the subscriber is being stopped: what is queued then is
        // stop()'s to throw away.
        for (size_t taken = 0; taken < most && !stopped(); ++taken)
        {
            if (timed && std::chrono::steady_clock::now() >= how.until)
                break;
            if (!pop(item))
                break;
            if (how.shared && !rearmed)
            {
                // Another thread may have the next message while this one
                // runs the callback on this.
                rearm();
                rearmed = true;
            }
            if (expired(item) || !read(item))
            {
                giveBackSeq(item.seq);
                dropBytes(item);
                continue;
            }
            if constexpr (SmallValueMessage<T>)
                callback_(item.msg); // const T&
            else
                callback_(std::move(item.msg)); // shared_ptr<T>
            ++ran;
        }
        if (!rearmed)
            rearm();
        return ran;
    }

    template <typename T>
    void Subscriber<T>::invokeTrampoline(SubscriberBase* obj, std::shared_ptr<void> msg)
    {
        auto* self = static_cast<Subscriber<T>*>(obj);
        if constexpr (SmallValueMessage<T>)
            self->callback_(*static_cast<T*>(msg.get())); // const T&
        else
            self->callback_(std::static_pointer_cast<T>(std::move(msg)));
    }

    template <typename T>
    size_t Subscriber<T>::drain(std::vector<ExecEntry>& out, size_t max_count)
    {
        static constexpr size_t kBulkSize = 256;
        thread_local Item bulk[kBulkSize];

        const size_t most   = std::min(max_count, sizeApprox());
        const size_t before = out.size();
        size_t       taken  = 0;
        while (taken < most && !stopped())
        {
            const size_t count = popBulk(bulk, std::min(kBulkSize, most - taken));
            if (count == 0)
                break;

            for (size_t i = 0; i < count; ++i)
            {
                // Emptied whatever becomes of it: the array outlives this
                // subscriber (thread_local), and a frame must go back to it now.
                Item& item = bulk[i];
                if (expired(item) || !read(item))
                {
                    giveBackSeq(item.seq);
                    item.msg = {};
                    dropBytes(item);
                    continue;
                }

                ExecEntry e;
                e.seq = item.seq;
                if (e.seq == 0) [[unlikely]]
                    e.seq = nextSeq(); // queued while no executor was attached: it takes its place now
                // Its own time, for an executor that orders by time; one
                // without (0) is given the executor's clock as it takes it.
                if constexpr (TimedMessage<T>)
                {
                    if constexpr (SmallValueMessage<T>)
                        e.time_ns = messageTime(item.msg);
                    else
                        e.time_ns = messageTime(*item.msg);
                }
                e.obj = this;
                e.invoke = &Subscriber<T>::invokeTrampoline;
                if constexpr (SmallValueMessage<T>)
                    e.msg = std::make_shared<T>(item.msg); // boxed for the type-erased entry
                else
                    e.msg = std::static_pointer_cast<void>(std::move(item.msg));
                item.msg = {};
                out.push_back(std::move(e));
            }
            taken += count;
        }

        rearm();
        return out.size() - before;
    }

    // ── Leaving ──────────────────────────────────────────────────────

    template <typename T>
    void Subscriber<T>::discardQueued()
    {
        // The queue may be long — it is, when this subscriber is stopped
        // because it could not keep up — and an executor that delivers in
        // sequence has to be told of every number that will not come.  So
        // they are reported a batch at a time, not one by one.
        static constexpr size_t kBatch = 1024;
        uint64_t seqs[kBatch];
        size_t   count = 0;

        Item item;
        while (pop(item))
        {
            if (item.seq == 0)
                continue; // queued while no executor was attached: nobody waits for it
            seqs[count++] = item.seq;
            if (count == kBatch)
            {
                giveBackSeqs({seqs, count});
                count = 0;
            }
        }
        giveBackSeqs({seqs, count});
    }

    template <typename T>
    void Subscriber<T>::unnumberQueued(ExecutorCore& numbered_by)
    {
        if (stopped())
            return; // stop() has emptied the queue

        // Producers may be adding to the queue meanwhile (without numbers:
        // the executor is off the callback group), so take what is there now.
        std::vector<Item> held(sizeApprox());
        size_t count = 0;
        while (count < held.size() && pop(held[count]))
        {
            giveBackSeq(numbered_by, held[count].seq);
            held[count].seq = 0;
            ++count;
        }
        for (size_t i = 0; i < count; ++i)
            push(std::move(held[i]));
    }
}
