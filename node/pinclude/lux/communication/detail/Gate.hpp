#pragma once
/// Gate — lets threads through while it is open; whoever shuts it can then
/// wait until the threads that were through have come out.  What the library
/// takes things away with while others may be at them: a topic's walks over
/// its subscribers (a subscriber must not go while one is in its queue), the
/// worker threads of MultiThreadedExecutor.
///
///     passer:   Gate::Pass pass(gate, count);  if (!pass) return;  ... use it ...
///     closer:   gate.shut();  gate.waitEmpty(count);  ... take it away ...
///
/// Who is through is counted on Count objects the gate does not own — one
/// per frequent passer (a publisher, say), so that passers do not all write
/// one shared word.  Passing costs two atomic operations and a load; the
/// gate's own words are only read while it is open.

#include <atomic>
#include <cstdint>

#include <lux/communication/detail/EventCount.hpp>

namespace lux::communication::detail
{
    class Gate
    {
    public:
        using Count = std::atomic<uint32_t>;

        Gate() = default;
        Gate(const Gate &) = delete;
        Gate &operator=(const Gate &) = delete;

        /// Go through on @p count.  False, and not counted, when the gate is
        /// shut.  (The passer counts itself first and then looks at the gate;
        /// shut() does the same the other way round: one sees the other.)
        bool tryEnter(Count &count) noexcept
        {
            count.fetch_add(1, std::memory_order_seq_cst);
            if (!shut_.load(std::memory_order_seq_cst)) [[likely]]
                return true;
            leave(count);
            return false;
        }

        /// Go through on @p count, waiting while the gate is shut.
        void enter(Count &count)
        {
            while (!tryEnter(count))
                events_.waitUntil([this] { return !shut_.load(std::memory_order_seq_cst); });
        }

        /// Come out again.
        void leave(Count &count) noexcept
        {
            if (count.fetch_sub(1, std::memory_order_seq_cst) == 1 && shut_.load(std::memory_order_seq_cst))
                [[unlikely]]
                events_.notifyAll(); // somebody may be waiting for this count to empty
        }

        /// Let nobody new through.  Those through already go on.
        void shut() noexcept { shut_.store(true, std::memory_order_seq_cst); }

        /// Let them through again, and wake those waiting in enter().
        void open() noexcept
        {
            shut_.store(false, std::memory_order_seq_cst);
            events_.notifyAll();
        }

        /// Wait until nobody is through on @p count.  After shut(), that
        /// stays so.
        void waitEmpty(const Count &count)
        {
            events_.waitUntil([&count] { return count.load(std::memory_order_seq_cst) == 0; });
        }

        /// Through the gate for as long as it exists.
        class Pass
        {
        public:
            Pass(Gate &gate, Count &count) noexcept : gate_(gate), count_(count), in_(gate.tryEnter(count)) {}
            ~Pass()
            {
                if (in_)
                    gate_.leave(count_);
            }
            Pass(const Pass &) = delete;
            Pass &operator=(const Pass &) = delete;

            /// Whether it got through (the gate was open).
            explicit operator bool() const noexcept { return in_; }

        private:
            Gate &gate_;
            Count &count_;
            bool in_;
        };

    private:
        std::atomic<bool> shut_{false};
        EventCount events_;
    };

} // namespace lux::communication::detail
