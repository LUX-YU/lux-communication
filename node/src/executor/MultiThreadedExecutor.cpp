#include "lux/communication/executor/MultiThreadedCore.hpp"
#include "lux/communication/executor/MultiThreadedExecutor.hpp"
#include "lux/communication/SubscriberBase.hpp"
#include "lux/communication/CallbackGroup.hpp"

#include <algorithm>
#include <thread>

namespace lux::communication
{
    namespace
    {
        size_t threadsFor(size_t asked)
        {
            if (asked > 0)
                return asked;
            return std::max<size_t>(std::thread::hardware_concurrency(), 2);
        }
    }

    MultiThreadedCore::MultiThreadedCore(size_t number_of_threads)
        // An unbounded queue: the running thread must never block handing a
        // subscriber over, since workers may be waiting for it to serve a
        // request (a callback stopping a subscriber).
        : thread_pool_(threadsFor(number_of_threads), /*queue_cap=*/0)
    {
    }

    MultiThreadedCore::~MultiThreadedCore()
    {
        shutdown();           // its subscribers' queued turns are cancelled (purge())
        thread_pool_.close(); // its tasks use the members that go next
    }

    void MultiThreadedCore::onReady(SubscriberBase* sub)
    {
        if (!inSpin())
        {
            // spinOnce() / spinSome() / spinAll(): on this thread.
            take(sub);
            return;
        }

        const CallbackGroup* group = sub->callbackGroup();
        const bool exclusive = group && group->type() == CallbackGroupType::MutuallyExclusive;

        std::shared_ptr<Turn> turn;
        {
            std::lock_guard lock(turns_mutex_);
            if (exclusive)
            {
                GroupState& state = groups_[group];
                if (state.busy)
                {
                    // Its turn comes when the group's running one ends.
                    state.waiting.push_back(sub);
                    return;
                }
                state.busy = true;
            }
            turn = queue(sub, exclusive ? group : nullptr);
        }
        hand(std::move(turn));
    }

    std::shared_ptr<MultiThreadedCore::Turn> MultiThreadedCore::queue(SubscriberBase* sub,
                                                                              const CallbackGroup* group)
    {
        auto turn   = std::make_shared<Turn>();
        turn->sub   = sub;
        turn->group = group;
        queued_[sub].push_back(turn);
        pending_.fetch_add(1, std::memory_order_acq_rel);
        return turn;
    }

    void MultiThreadedCore::hand(std::shared_ptr<Turn> turn)
    {
        thread_pool_.submit([this, turn = std::move(turn)]
        {
            run(*turn);
            pending_.fetch_sub(1, std::memory_order_acq_rel);
            progress_.notifyAll();
        });
    }

    void MultiThreadedCore::run(Turn& turn)
    {
        // Through the gate first: while it is shut, the running thread may
        // be letting go of this very subscriber, and cancel the turn.
        gate_.enter(inside_);
        {
            std::lock_guard lock(turns_mutex_);
            if (auto it = queued_.find(turn.sub); it != queued_.end())
            {
                auto& turns = it->second;
                turns.erase(std::remove_if(turns.begin(), turns.end(),
                                           [&](const std::shared_ptr<Turn>& t) { return t.get() == &turn; }),
                            turns.end());
                if (turns.empty())
                    queued_.erase(it);
            }
        }
        if (!turn.cancelled.load(std::memory_order_acquire))
        {
            RunScope scope(*this, RunScope::As::Worker);
            detail::TakeLimits how;
            how.most   = kMaxPerTurn;
            how.shared = turn.group == nullptr; // Reentrant: other workers may take its next messages meanwhile
            takeOn(turn.sub, how);
        }
        gate_.leave(inside_);

        if (!turn.group)
            return;

        // A MutuallyExclusive group: the next of its subscribers ready
        // meanwhile, or the group is free.  Recorded as handed over under
        // the same lock it is taken off the waiting list with, so that a
        // purge() of it finds it in one place or the other.
        std::shared_ptr<Turn> next;
        {
            std::lock_guard lock(turns_mutex_);
            auto it = groups_.find(turn.group);
            if (it == groups_.end())
                return;
            GroupState& state = it->second;
            if (state.waiting.empty())
            {
                groups_.erase(it);
                return;
            }
            SubscriberBase* sub = state.waiting.front();
            state.waiting.pop_front();
            next = queue(sub, turn.group);
        }
        hand(std::move(next));
    }

    void MultiThreadedCore::purge(SubscriberBase* sub)
    {
        // At a safe point: the gate is shut, so a queued turn of it has not
        // started, and will find itself cancelled when it does.
        std::lock_guard lock(turns_mutex_);
        if (auto it = queued_.find(sub); it != queued_.end())
        {
            for (auto& turn : it->second)
                turn->cancelled.store(true, std::memory_order_release);
            queued_.erase(it);
        }
        for (auto& [group, state] : groups_)
            state.waiting.erase(std::remove(state.waiting.begin(), state.waiting.end(), sub), state.waiting.end());
    }

    void MultiThreadedCore::afterSpin()
    {
        // A worker may be waiting for a request of its own to be served
        // (stopping a subscriber, removing a node): served meanwhile.
        serveUntil([this] { return pending_.load(std::memory_order_acquire) == 0; });
    }

    void MultiThreadedCore::quiesce()
    {
        // The caller is the running thread or stands in for it, so no new
        // turn is handed over by it meanwhile (a worker handing its group's
        // next one over waits at the gate before it starts).  A worker
        // blocked waiting for a request (release(), removeNode()) has
        // stepped out of the gate, and is not waited for.
        gate_.shut();
        gate_.waitEmpty(inside_);
    }

    void MultiThreadedCore::resume()
    {
        gate_.open();
    }

    void MultiThreadedCore::workerWaiting(bool waiting)
    {
        if (waiting)
            gate_.leave(inside_);
        else
            gate_.enter(inside_); // back into its callback, once the requests are done
    }


    // ── The public class ──

    MultiThreadedExecutor::MultiThreadedExecutor(size_t number_of_threads)
        : ExecutorBase(std::make_unique<MultiThreadedCore>(number_of_threads))
    {
    }
    MultiThreadedExecutor::~MultiThreadedExecutor() = default;
}
