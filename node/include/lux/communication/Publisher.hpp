#pragma once
/// Publisher<T> — created with Node::createPublisher<T>(topic_name, opts).
///
/// publish() hands the message to the subscribers of the topic wherever they
/// are: by pointer within this process, through shared memory to other
/// processes on this machine, over the network to other machines.  Which of
/// those exist is the business of PublisherBase; this class adds what depends
/// on the message type.

#include <memory>
#include <string>
#include <utility>

#include <lux/communication/LoanedMessage.hpp>
#include <lux/communication/MessageTraits.hpp>
#include <lux/communication/PublisherBase.hpp>
#include <lux/communication/PublisherOptions.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/detail/EndpointKey.hpp>
#include <lux/communication/detail/Codecs.hpp>

namespace lux::communication
{
    class Node;

    template <typename T>
    class Subscriber;

    template <typename T>
    class Publisher final : public PublisherBase
    {
    public:
        /// Through Node::createPublisher() only: nobody else has a key.
        Publisher(detail::EndpointKey, const std::string& topic_name, Node& node, const PublisherOptions& opts);

        ~Publisher() override { retire(); }

        // ── Publish API ────────────────────────────────────────────

        /// Hand @p msg to every subscriber.
        void publish(const T& msg);

        /// The same for a message that is already shared: subscribers in this
        /// process get the pointer, not a copy.  @p msg must not be null.
        void publish(std::shared_ptr<T> msg);

        /// Construct the message in place and publish it.
        template <typename... Args>
        void emplace(Args&&... args);

        /// Borrow a message to fill in place (TriviallyCopyableMessage only).
        ///
        /// Always returns a message.  It lies in shared memory when
        /// subscribers in other processes are connected, so that publishing
        /// it copies nothing on this side; see LoanedMessage.
        auto loan() -> LoanedMessage<T>
            requires TriviallyCopyableMessage<T>;

        /// Publish a loaned message to every subscriber, like publish(const T&).
        /// The loan is empty afterwards.
        void publish(LoanedMessage<T>&& loaned)
            requires TriviallyCopyableMessage<T>;

    private:
        /// Subscribers in this process.  @p make gives the message in the form
        /// their queues store it — called only when there is one to give it
        /// to, so that a message nobody here reads is not copied.
        template <typename Make>
        void publishIntra(Make&& make);

        /// The stored form of @p msg, copied.
        static detail::stored_msg_t<T> stored(const T& msg)
        {
            if constexpr (SmallValueMessage<T>)
                return msg; // by value: trivially copyable and small
            else
                return std::make_shared<T>(msg);
        }

        /// Subscribers everywhere else.  Returns at once when there are none.
        /// @p loaned is the message's block when it already lies in the data pool.
        void publishRemote(const T& msg, const detail::PoolLoan* loaned = nullptr);
    };
}

// ═══════════════════════════════════════════════════════════════════
//  Template implementation
// ═══════════════════════════════════════════════════════════════════
#include <lux/communication/Node.hpp>
#include <lux/communication/Subscriber.hpp>

namespace lux::communication
{
    template <typename T>
    Publisher<T>::Publisher(detail::EndpointKey, const std::string& topic_name, Node& node,
                            const PublisherOptions& opts)
        : PublisherBase(&node, node.domain().template createOrGetTopic<T>(topic_name),
                        topic_name, detail::messageType<T>(), detail::codecsOf<T>(), opts)
    {
        start();
    }

    template <typename T>
    void Publisher<T>::publish(const T& msg)
    {
        if (stopped()) [[unlikely]]
            return;

        publishIntra([&] { return stored(msg); });
        publishRemote(msg);
    }

    template <typename T>
    void Publisher<T>::publish(std::shared_ptr<T> msg)
    {
        if (stopped()) [[unlikely]]
            return;

        publishIntra([&]() -> detail::stored_msg_t<T> {
            if constexpr (SmallValueMessage<T>)
                return *msg;
            else
                return msg; // shared, not moved: still needed below
        });

        publishRemote(*msg);
    }

    template <typename T>
    template <typename... Args>
    void Publisher<T>::emplace(Args&&... args)
    {
        if (stopped()) [[unlikely]]
            return;

        if constexpr (SmallValueMessage<T>)
        {
            T val(std::forward<Args>(args)...);
            publish(val);
        }
        else
        {
            publish(std::make_shared<T>(std::forward<Args>(args)...));
        }
    }

    template <typename T>
    template <typename Make>
    void Publisher<T>::publishIntra(Make&& make)
    {
        // The walk is what keeps the subscribers alive meanwhile.
        const auto subscribers = walkSubscribers();
        const size_t n = subscribers.size();
        if (n == 0)
            return; // nobody here: nothing to make
        detail::stored_msg_t<T> msg = make();
        for (size_t i = 0; i < n; ++i)
        {
            auto* sub = static_cast<Subscriber<T>*>(subscribers[i]);

            if (i + 1 < n)
                sub->enqueue(msg);            // a copy for all but the last
            else
                sub->enqueue(std::move(msg));
        }
    }

    template <typename T>
    void Publisher<T>::publishRemote(const T& msg, const detail::PoolLoan* loaned)
    {
        // Nobody is connected unless the message has an encoding the
        // subscriber has as well; which one, the base knows.
        if (hasRemotePeers())
            sendRemote(&msg, loaned);
    }

    // ── Loans ────────────────────────────────────────────────────────

    template <typename T>
    auto Publisher<T>::loan() -> LoanedMessage<T>
        requires TriviallyCopyableMessage<T>
    {
        // In the data pool when a subscriber in another process will read it
        // from there; otherwise on the heap, which costs same-process
        // subscribers nothing.
        if (auto block = allocateLoan(sizeof(T), alignof(T)))
            return LoanedMessage<T>(std::move(block));
        return LoanedMessage<T>(std::make_shared<T>());
    }

    template <typename T>
    void Publisher<T>::publish(LoanedMessage<T>&& loaned)
        requires TriviallyCopyableMessage<T>
    {
        if (!loaned)
            return;

        if (stopped()) [[unlikely]]
        {
            loaned.cancel(); // as after any publish(): the loan is empty
            return;
        }

        if (loaned.heap_)
        {
            // An ordinary message that happens to be allocated already.
            publish(std::move(loaned.heap_));
        }
        else if (!ownsLoan(loaned.block_))
        {
            // Borrowed from another publisher: its block means nothing to our
            // subscribers, so the message goes out as a plain copy.
            publish(*loaned.msg_);
        }
        else
        {
            // In the pool: same-process subscribers get a copy, subscribers
            // in other processes a reference to the block.
            const T& msg = *loaned.msg_;
            publishIntra([&] { return stored(msg); });
            publishRemote(msg, &loaned.block_);
        }

        loaned.cancel(); // gives back the loan's own reference; the loan is now empty
    }
}
