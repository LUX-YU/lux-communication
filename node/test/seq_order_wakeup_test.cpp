/**
 * @file seq_order_wakeup_test.cpp
 * @brief Lost-wakeup stress test for SeqOrderedExecutor::spinSome().
 *
 * Mirrors a gated dataset source: a producer thread may only publish while it
 * holds one of `capacity` in-flight slots, and the subscriber callback returns
 * the slot. If the executor ever strands a delivered message (ready flag set
 * but the subscriber no longer queued), the producer blocks on the gate and
 * the pipeline stops — the watchdog then fails the test.
 *
 * A second topic with its own publisher keeps the ready batch multi-entry, and
 * the producer inserts small random delays so the publish lands at varying
 * points of drainAndExecute (between a drain and the absorb step is the
 * historical failure window).
 *
 * usage: seq_order_wakeup_test [messages=2000000] [capacity=1] [watchdog_s=5]
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>

#include <lux/communication/Node.hpp>
#include <lux/communication/executor/SeqOrderedExecutor.hpp>

namespace comm = lux::communication;

namespace
{
    struct Gate
    {
        explicit Gate(int capacity) : free(capacity) {}

        bool acquire(const std::atomic<bool>& stop)
        {
            std::unique_lock lk(m);
            cv.wait(lk, [&] { return free > 0 || stop.load(); });
            if (stop.load())
                return false;
            --free;
            return true;
        }

        void release()
        {
            {
                std::lock_guard lk(m);
                ++free;
            }
            cv.notify_one();
        }

        void wake()
        {
            cv.notify_all();
        }

        std::mutex              m;
        std::condition_variable cv;
        int                     free;
    };

    struct Msg
    {
        std::uint64_t index;
    };

    comm::NodeOptions intraOpts()
    {
        return {.reach = lux::communication::Reach::Process};
    }
}

int main(int argc, char** argv)
{
    const std::uint64_t messages = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2000000ull;
    const int           capacity = argc > 2 ? std::atoi(argv[2]) : 1;
    const int           watchdog_s = argc > 3 ? std::atoi(argv[3]) : 5;

    comm::Domain domain(7);
    comm::Node   node("wakeup_test_node", domain, intraOpts());

    auto pub_gated = node.createPublisher<Msg>("/gated");
    auto pub_noise = node.createPublisher<Msg>("/noise");

    Gate                       gate(capacity);
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> noise_received{0};
    std::atomic<bool>          stop{false};
    std::uint64_t              expected = 0;
    bool                       order_ok = true;

    auto sub_gated = node.createSubscriber<Msg>("/gated", [&](const Msg& m) {
        if (m.index != expected)
            order_ok = false;
        ++expected;
        received.fetch_add(1, std::memory_order_release);
        gate.release();
    });
    auto sub_noise = node.createSubscriber<Msg>("/noise", [&](const Msg&) {
        noise_received.fetch_add(1, std::memory_order_relaxed);
    });

    comm::SeqOrderedExecutor executor;
    executor.addNode(node);

    std::thread producer([&] {
        std::mt19937 rng(12345);
        std::uniform_int_distribution<int> spin(0, 200);
        for (std::uint64_t i = 0; i < messages; ++i)
        {
            if (!gate.acquire(stop))
                return;
            for (int k = spin(rng); k > 0; --k)
                std::atomic_signal_fence(std::memory_order_seq_cst); // short, variable delay
            pub_gated->publish(Msg{i});
        }
    });
    std::thread noise([&] {
        std::uint64_t i = 0;
        while (!stop.load(std::memory_order_relaxed))
        {
            pub_noise->publish(Msg{i++});
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });

    const auto    start = std::chrono::steady_clock::now();
    auto          last_progress = start;
    std::uint64_t last = 0;
    bool          stalled = false;
    while (received.load(std::memory_order_acquire) < messages)
    {
        executor.spinSome();
        const auto now = std::chrono::steady_clock::now();
        const auto cur = received.load(std::memory_order_acquire);
        if (cur != last)
        {
            last = cur;
            last_progress = now;
        }
        else if (now - last_progress > std::chrono::seconds(watchdog_s))
        {
            stalled = true;
            break;
        }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    stop.store(true);
    gate.wake();
    producer.join();
    noise.join();
    executor.removeNode(node);

    std::printf("seq_order_wakeup_test: received %llu/%llu gated (noise %llu) in %.2f s, capacity=%d%s%s\n",
                static_cast<unsigned long long>(received.load()), static_cast<unsigned long long>(messages),
                static_cast<unsigned long long>(noise_received.load()), secs, capacity,
                stalled ? " -- STALLED (lost wakeup)" : "", order_ok ? "" : " -- ORDER VIOLATION");
    return (stalled || !order_ok) ? 1 : 0;
}
