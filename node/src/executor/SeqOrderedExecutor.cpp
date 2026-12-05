#include "lux/communication/executor/SeqOrderedCore.hpp"
#include "lux/communication/executor/SeqOrderedExecutor.hpp"
#include "lux/communication/SubscriberBase.hpp"

namespace lux::communication
{
    SeqOrderedCore::SeqOrderedCore()
    {
        drain_buffer_.reserve(kMaxDrainPerSubscriber * 2);
    }

    SeqOrderedCore::~SeqOrderedCore()
    {
        shutdown();
    }



    void SeqOrderedCore::skipSeq(uint64_t seq)
    {
        std::lock_guard lock(skipped_mutex_);
        skipped_.insert(seq);
        has_skipped_.store(true, std::memory_order_release);
    }

    void SeqOrderedCore::skipSeqs(std::span<const uint64_t> seqs)
    {
        if (seqs.empty())
            return;
        // One lock for all of them: the spinning thread takes the same one
        // every time it looks for the next number.
        std::lock_guard lock(skipped_mutex_);
        for (const uint64_t seq : seqs)
            skipped_.insert(seq);
        has_skipped_.store(true, std::memory_order_release);
    }

    bool SeqOrderedCore::stepOverSkipped()
    {
        if (!has_skipped_.load(std::memory_order_acquire))
            return false;

        std::lock_guard lock(skipped_mutex_);
        const uint64_t waiting_for = buffer_.nextSeq();
        const uint64_t next = skipped_.skipFrom(waiting_for);
        if (skipped_.empty())
            has_skipped_.store(false, std::memory_order_release);
        if (next == waiting_for)
            return false; // not dropped: still on its way

        buffer_.setNextSeq(next);
        return true;
    }

    void SeqOrderedCore::purge(SubscriberBase* sub)
    {
        last_drained_.erase(sub);

        // Taken from it and waiting for their turn: these numbers will not
        // be delivered any more.
        std::lock_guard lock(skipped_mutex_);
        buffer_.eraseIf(
            [sub](const ExecEntry& e) { return e.obj == sub; },
            [this](uint64_t seq) { skipped_.insert(seq); });
        if (!skipped_.empty())
            has_skipped_.store(true, std::memory_order_release);
    }

    // ── The executor's hooks ──

    void SeqOrderedCore::onReady(SubscriberBase* sub)
    {
        // Far ahead of the number the buffer waits for: one message this
        // turn, so that the subscriber holding that number catches up.  The
        // same in spinSome() / spinAll(): a pass gives such turns until what
        // was queued before it is delivered (passUnfinished()), rather than
        // taking a subscriber's whole queue at once — which would put almost
        // all of it beyond the ring (two subscribers' numbers interleave).
        size_t count = kMaxDrainPerSubscriber;
        const uint64_t next = buffer_.nextSeq();
        auto mark = last_drained_.find(sub);
        if (mark != last_drained_.end() && mark->second > next && mark->second - next >= kMaxWindow)
            count = 1;

        // Drained in the turn itself: the subscriber was taken off the ready
        // queue and nothing else schedules it until a drain clears its flag
        // (and queues it again if messages remain).
        drain_buffer_.clear();
        drain(sub, drain_buffer_, count);
        if (drain_buffer_.empty())
            return;

        if (mark != last_drained_.end())
            mark->second = drain_buffer_.back().seq;
        else
            last_drained_.emplace(sub, drain_buffer_.back().seq);
        for (auto& e : drain_buffer_)
            buffer_.put(std::move(e));
    }

    void SeqOrderedCore::beginPass()
    {
        pass_until_ = seqIssued();
        pass_seen_  = buffer_.nextSeq();
    }

    bool SeqOrderedCore::passUnfinished()
    {
        // Another round while numbers queued before the pass are still to
        // be delivered — and the last rounds got somewhere: stuck on a number
        // that has not arrived yet, the pass ends.
        const uint64_t next = buffer_.nextSeq();
        const bool moved = next != pass_seen_;
        pass_seen_ = next;
        return moved && next < pass_until_;
    }

    bool SeqOrderedCore::runHeld()
    {
        return executeConsecutive() > 0;
    }

    size_t SeqOrderedCore::executeConsecutive()
    {
        size_t executed = 0;
        ExecEntry entry;

        do
        {
            // As many as the call under way may run (spinOnce(): one).
            while (mayRunCallback() && buffer_.tryPopNext(entry))
            {
                entry.run();
                ranCallbacks(1);
                ++executed;
            }
            if (!mayRunCallback())
                break;
            // Stuck on a number: carry on if it is one that was dropped.
        } while (stepOverSkipped());

        return executed;
    }


    // ── The public class ──

    SeqOrderedExecutor::SeqOrderedExecutor() : ExecutorBase(std::make_unique<SeqOrderedCore>()) {}
    SeqOrderedExecutor::~SeqOrderedExecutor() = default;

    SeqOrderedExecutor::Stats SeqOrderedExecutor::stats() const
    {
        const ReorderBufferStats& s = static_cast<SeqOrderedCore&>(core()).stats();
        return Stats{s.in_window, s.beyond_window, s.max_ahead, s.dropped_behind};
    }
    void   SeqOrderedExecutor::resetStats() { static_cast<SeqOrderedCore&>(core()).resetStats(); }
    size_t SeqOrderedExecutor::heldCount() const { return static_cast<SeqOrderedCore&>(core()).heldCount(); }
}
