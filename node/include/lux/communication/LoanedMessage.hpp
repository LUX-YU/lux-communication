#pragma once
/// LoanedMessage — a message the publisher lends out to be filled in place.
///
/// Usage:
///   auto loan = publisher.loan();
///   loan->x = 42;
///   loan->y = 3.14;
///   publisher.publish(std::move(loan));
///
/// A loan always has a message to fill.  Where that message lives is the
/// publisher's business: in its shared-memory data pool when subscribers in
/// other processes will read it from there (no copy on the publishing side),
/// otherwise on the heap (no copy for subscribers in this process).  Either
/// way publish() delivers it to every subscriber, and a loan that goes out of
/// scope unpublished simply gives its storage back.
///
/// Loans are for TriviallyCopyableMessage types, whose bytes in memory are also
/// their bytes on the wire.

#include <memory>
#include <new>
#include <utility>

#include <lux/communication/PublisherBase.hpp>
#include <lux/communication/detail/Codecs.hpp>

namespace lux::communication
{
    template <typename T>
    class Publisher;

    template <typename T>
    class LoanedMessage
    {
        static_assert(TriviallyCopyableMessage<T>,
                      "LoanedMessage requires a TriviallyCopyableMessage type. "
                      "Other types are published with publish(const T&).");

    public:
        /// An empty loan (what a moved-from or cancelled one looks like).
        LoanedMessage() = default;
        ~LoanedMessage() { cancel(); }

        // Move-only.
        LoanedMessage(LoanedMessage&& o) noexcept
            : block_(std::move(o.block_)), heap_(std::move(o.heap_)),
              msg_(std::exchange(o.msg_, nullptr))
        {
        }
        LoanedMessage& operator=(LoanedMessage&& o) noexcept
        {
            if (this != &o)
            {
                cancel();
                block_ = std::move(o.block_);
                heap_ = std::move(o.heap_);
                msg_ = std::exchange(o.msg_, nullptr);
            }
            return *this;
        }
        LoanedMessage(const LoanedMessage&)            = delete;
        LoanedMessage& operator=(const LoanedMessage&) = delete;

        /// The message being filled.
        T*       get() noexcept { return msg_; }
        const T* get() const noexcept { return msg_; }
        T&       operator*() noexcept { return *msg_; }
        T*       operator->() noexcept { return msg_; }
        const T& operator*() const noexcept { return *msg_; }
        const T* operator->() const noexcept { return msg_; }

        /// False only for an empty (default-constructed, moved-from,
        /// published or cancelled) loan.
        explicit operator bool() const noexcept { return msg_ != nullptr; }
        bool     valid() const noexcept { return msg_ != nullptr; }

        /// Give the message back unpublished.  The loan becomes empty.
        void cancel() noexcept
        {
            block_.release();
            heap_.reset();
            msg_ = nullptr;
        }

    private:
        friend class Publisher<T>;

        /// A message in the publisher's data pool.  @p block carries one
        /// reference, which the loan takes over.
        explicit LoanedMessage(detail::PoolLoan block)
            : block_(std::move(block)), msg_(new (block_.payload) T{})
        {
        }

        /// A message on the heap.
        explicit LoanedMessage(std::shared_ptr<T> heap)
            : heap_(std::move(heap)), msg_(heap_.get())
        {
        }

        detail::PoolLoan   block_; ///< set when the message is in the pool
        std::shared_ptr<T> heap_;  ///< set when it is on the heap
        T*                 msg_ = nullptr;
    };
}
