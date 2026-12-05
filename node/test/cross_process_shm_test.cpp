/**
 * @file cross_process_shm_test.cpp
 * @brief End-to-end pub/sub between processes over the SHM transport,
 *        using the unified Node API with default NodeOptions (network off).
 *
 * Same-process pub/sub always takes the Intra path, so SHM discovery and the
 * Subscriber's SHM receive path can only be exercised with a second process.
 * The test re-launches its own executable as the peer(s):
 *
 *   1  subscriber first, publisher process joins
 *   2  publisher first, subscriber process joins
 *   3  one publisher, two subscriber processes (join + leave)
 *   4  a subscriber with a different message type is not connected
 *   5  two subscribers on one topic inside one process, one of them leaves
 *   6  two publishers on one topic inside one process, one of them leaves
 *   7  a subscriber on a SeqOrderedExecutor joins a stream already under way
 *   8  messages larger than a ring slot, single subscriber process
 *   9  large messages, two publisher processes x two subscriber processes
 *  10  a process whose registration was reclaimed registers again
 *  11  messages published through loan()
 *  12  a process stopped for longer than the stale timeout keeps its connections
 *  13  publisher nodes destroyed while another thread sends through their publishers
 *  14  a Reliable flood reaches a subscriber process complete
 *  15  BestEffort messages lost on a small ring are counted exactly
 *  16  a Reliable publisher does not stall when its subscriber's process is killed
 *  17  what a killed subscriber held of the data pool is given back
 *  18  a frozen subscriber holds a Reliable publisher up once, then is skipped (twice, reported each time)
 *  19  a subscriber that unsubscribes (its process stays) does not hold a Reliable flood up
 *  23  the subscribers of one node share the channel: a filter, a history depth, one leaving,
 *      one joining, all leaving and one coming straight back
 *  24  subscribers of one node come and go while it receives (some stop in their own
 *      callback), and the node is destroyed in the middle of the stream
 *  25  three subscribers of one node: a message too large to be kept as bytes is decoded once for all of them
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include <lux/communication/Node.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/executor/SeqOrderedExecutor.hpp>
#include <lux/communication/executor/MultiThreadedExecutor.hpp>
#include <lux/communication/Domain.hpp>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/discovery/ShmRegistry.hpp> // private header: scenario 10 plays the garbage collector
#include <lux/communication/detail/Hash.hpp>
#include <lux/communication/transport/ShmNames.hpp>      // private headers: scenario 20 looks for a ring
#include <lux/communication/transport/ShmRingReader.hpp>
#include <lux/communication/transport/ShmDataPool.hpp>

#include <lux/communication/discovery/DiscoveryService.hpp>

#include "test_support.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#endif

namespace comm = lux::communication;
using namespace std::chrono_literals;
using std::chrono::milliseconds;

namespace
{
    struct Msg
    {
        int32_t seq;
        int32_t origin; // which publisher sent it (scenario 6)
        double payload[4];
    };

    /// What another program might mistakenly use for the same topic.
    struct OtherMsg
    {
        double x;
        double y;
    };

    /// A message that writes itself, and counts how often it is read back
    /// (scenario 25).  (The string keeps it from being copied as it lies.)
    struct CountedMsg
    {
        int32_t seq = 0;
        std::string note;
    };
    std::atomic<int> g_decoded{0};
    size_t lux_serialized_size(const CountedMsg &m) { return sizeof(m.seq) + m.note.size(); }
    size_t lux_serialize(const CountedMsg &m, void *buf, size_t max)
    {
        const size_t size = lux_serialized_size(m);
        if (max < size)
            return 0;
        std::memcpy(buf, &m.seq, sizeof(m.seq));
        std::memcpy(static_cast<char *>(buf) + sizeof(m.seq), m.note.data(), m.note.size());
        return size;
    }
    bool lux_deserialize(CountedMsg &m, const void *buf, size_t len)
    {
        if (len < sizeof(m.seq))
            return false;
        std::memcpy(&m.seq, buf, sizeof(m.seq));
        m.note.assign(static_cast<const char *>(buf) + sizeof(m.seq), len - sizeof(m.seq));
        g_decoded.fetch_add(1);
        return true;
    }

    /// Far larger than the pool threshold, and than the small ring slots of scenario 8.
    constexpr size_t kBigBytes = 256 * 1024;
    struct BigMsg
    {
        int32_t seq;
        uint32_t origin;
        uint8_t data[kBigBytes];
    };

    uint8_t bigByte(uint32_t origin, int32_t seq, size_t i)
    {
        return static_cast<uint8_t>(origin * 97u + static_cast<uint32_t>(seq) * 31u + i * 7u);
    }

    void fillBig(BigMsg &m, uint32_t origin, int32_t seq)
    {
        m.seq = seq;
        m.origin = origin;
        for (size_t i = 0; i < kBigBytes; ++i)
            m.data[i] = bigByte(origin, seq, i);
    }

    bool bigIntact(const BigMsg &m)
    {
        if (m.origin > 1 || m.seq < 0)
            return false;
        for (size_t i = 0; i < kBigBytes; ++i)
            if (m.data[i] != bigByte(m.origin, m.seq, i))
                return false;
        return true;
    }

    constexpr int kWanted = 20;                 // messages the subscriber must see
    constexpr auto kSubscriberTimeout = 10s;    // generous: CI machines are slow
    constexpr auto kChildPublishTime = 3s;
    constexpr auto kPublishPeriod = 5ms;
    constexpr auto kBigPublishPeriod = 10ms;

    std::string topicFor(int scenario)
    {
        return "xproc/scenario_" + std::to_string(scenario);
    }

    size_t domainFor(int scenario)
    {
        return 4242 + static_cast<size_t>(scenario);
    }

    struct Stopwatch
    {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        int64_t ms() const
        {
            return std::chrono::duration_cast<milliseconds>(
                       std::chrono::steady_clock::now() - t0).count();
        }
    };

    /// What one subscriber saw of one publisher.  Filled on the executor
    /// thread, read once that thread has stopped.
    struct Stream
    {
        std::vector<int32_t> seqs;
        int64_t last_rx_ms = -1;

        void record(int32_t seq, const Stopwatch &clock)
        {
            seqs.push_back(seq);
            last_rx_ms = clock.ms();
        }
    };

    enum class Gaps
    {
        Forbidden, ///< every message must arrive, in order
        Allowed,   ///< the scenario may interrupt the stream
        Required,  ///< the scenario interrupts the stream; it must have noticed
    };

    /// Check that a stream stayed healthy over @p duration, up to @p end_ms.
    /// Returns 0, or a code naming what went wrong.
    int checkStream(const char *who, const Stream &s, int64_t end_ms,
                    milliseconds duration, Gaps gaps)
    {
        // Deliberately far below the nominal rate: sleep_for(kPublishPeriod) can
        // take 3x longer under Windows' default timer granularity, and CI is
        // slower still.  A stream that broke is caught by the checks below;
        // this one only rules out "almost nothing arrived".
        const size_t min_count = static_cast<size_t>(duration / 100ms);
        if (s.seqs.size() < min_count)
        {
            std::cerr << "\n  " << who << ": only " << s.seqs.size()
                      << " messages (wanted >= " << min_count << ")\n";
            return 10;
        }

        size_t breaks = 0;
        for (size_t i = 1; i < s.seqs.size(); ++i)
        {
            if (s.seqs[i] == s.seqs[i - 1] + 1)
                continue;
            if (breaks++ == 0 && gaps == Gaps::Forbidden)
            {
                std::cerr << "\n  " << who << ": sequence break " << s.seqs[i - 1] << " -> "
                          << s.seqs[i] << " at message " << i << " of " << s.seqs.size() << "\n";
            }
        }
        if (breaks > 0 && gaps == Gaps::Forbidden)
            return 11;

        if (end_ms - s.last_rx_ms > 500)
        {
            std::cerr << "\n  " << who << ": stream stalled " << (end_ms - s.last_rx_ms)
                      << " ms before the end (" << s.seqs.size() << " messages)\n";
            return 12;
        }
        if (breaks == 0 && gaps == Gaps::Required)
        {
            std::cerr << "\n  " << who << ": the stream was never interrupted\n";
            return 13;
        }
        return 0;
    }

    // ── Subscriber roles ────────────────────────────────────────────────────

    /// Subscribe and wait for kWanted messages.  Returns the number received.
    template <typename Executor>
    int runSubscriber(int scenario)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_sub", domain);

        std::atomic<int> received{0};
        auto sub = node.createSubscriber<Msg>(
            topicFor(scenario),
            [&](const Msg &) { received.fetch_add(1, std::memory_order_relaxed); });

        Executor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });

        const auto deadline = std::chrono::steady_clock::now() + kSubscriberTimeout;
        while (received.load() < kWanted && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);

        executor.stop();
        spin.join();
        node.stop();
        return received.load();
    }

    /// Subscribe for a fixed time and check the stream stayed healthy throughout:
    /// enough messages, consecutive sequence numbers (each subscriber owns its
    /// ring, so nothing may be lost, duplicated or stolen by another reader),
    /// and still flowing at the end.
    int runWatcher(int scenario, milliseconds duration, Gaps gaps)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_watch", domain);

        Stopwatch clock;
        Stream stream;
        stream.seqs.reserve(4096);
        auto sub = node.createSubscriber<Msg>(
            topicFor(scenario),
            [&](const Msg &m) { stream.record(m.seq, clock); });

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        const int64_t end_ms = clock.ms();
        executor.stop();
        spin.join();
        node.stop();

        return checkStream("watcher", stream, end_ms, duration, gaps);
    }

    /// Two subscribers on the topic, each in its own Node, both in this
    /// process.  Each must get every message; when the first one leaves half
    /// way through, the second must not notice.
    int runTwoSubscribers(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node_a("xproc_sub_a", domain);
        comm::Node node_b("xproc_sub_b", domain);

        Stopwatch clock;
        Stream a, b;
        auto sub_a = node_a.createSubscriber<Msg>(
            topicFor(scenario), [&](const Msg &m) { a.record(m.seq, clock); });
        auto sub_b = node_b.createSubscriber<Msg>(
            topicFor(scenario), [&](const Msg &m) { b.record(m.seq, clock); });

        comm::SingleThreadedExecutor executor;
        executor.addNode(node_a);
        executor.addNode(node_b);
        std::thread spin([&] { executor.spin(); });

        std::this_thread::sleep_for(duration / 2);
        const int64_t a_end_ms = clock.ms();
        sub_a->stop();
        std::this_thread::sleep_for(duration / 2);
        const int64_t end_ms = clock.ms();

        executor.stop();
        spin.join();
        node_a.stop();
        node_b.stop();

        if (int rc = checkStream("subscriber A", a, a_end_ms, duration / 2, Gaps::Forbidden))
            return 100 + rc;
        if (int rc = checkStream("subscriber B", b, end_ms, duration, Gaps::Forbidden))
            return 200 + rc;
        return 0;
    }

    /// Scenario 23: five subscribers of one node on the topic, which share
    /// the channel from the publisher — one ring.  Each gets what is its: one
    /// everything, one what its filter lets through, one with a history of
    /// one; one leaves half way, and the others do not notice; one joins
    /// then, and gets everything from there, nothing counted lost.  Then all
    /// of them leave and one comes straight back: it gets a channel again.
    int runSharedNode(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_shared", domain);

        Stopwatch clock;
        Stream all, evens, leaver, joiner, back;
        std::atomic<int> latest{0};
        comm::SubscriberOptions one;
        one.qos.keep_last = 1;
        auto a = node.createSubscriber<Msg>(topicFor(scenario), [&](const Msg &m) { all.record(m.seq, clock); });
        auto b = node.createSubscriber<Msg>(
            topicFor(scenario), [&](const Msg &m) { evens.record(m.seq, clock); }, comm::SubscriberOptions{},
            [](const Msg &m) { return m.seq % 2 == 0; });
        auto c = node.createSubscriber<Msg>(
            topicFor(scenario), [&](std::shared_ptr<Msg> m) { latest.fetch_add(m ? 1 : 0); }, one);
        auto d = node.createSubscriber<Msg>(topicFor(scenario), [&](const Msg &m) { leaver.record(m.seq, clock); });

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });

        std::this_thread::sleep_for(duration / 2);
        const int64_t half_ms = clock.ms();
        d->stop();
        auto e = node.createSubscriber<Msg>(topicFor(scenario), [&](const Msg &m) { joiner.record(m.seq, clock); });
        std::this_thread::sleep_for(duration / 2);
        const int64_t end_ms = clock.ms();

        // All of them leave; one comes straight back.
        a->stop();
        b->stop();
        c->stop();
        e->stop();
        auto f = node.createSubscriber<Msg>(topicFor(scenario), [&](const Msg &m) { back.record(m.seq, clock); });
        std::this_thread::sleep_for(1000ms);
        const int64_t back_end_ms = clock.ms();

        executor.stop();
        spin.join();
        node.stop();

        if (int rc = checkStream("everything", all, end_ms, duration, Gaps::Forbidden))
            return 100 + rc;
        for (size_t i = 1; i < evens.seqs.size(); ++i)
        {
            if (evens.seqs[i] != evens.seqs[i - 1] + 2 || evens.seqs[i] % 2 != 0)
            {
                std::cerr << "\n  filtered: " << evens.seqs[i - 1] << " -> " << evens.seqs[i] << "\n";
                return 201;
            }
        }
        if (evens.seqs.size() < all.seqs.size() / 3)
            return 202;
        if (latest.load() == 0)
            return 300;
        if (int rc = checkStream("leaving half way", leaver, half_ms, duration / 2, Gaps::Forbidden))
            return 400 + rc;
        if (int rc = checkStream("joining half way", joiner, end_ms, duration / 2, Gaps::Forbidden))
            return 500 + rc;
        if (e->lostMessageCount() != 0 || a->lostMessageCount() != 0)
        {
            std::cerr << "\n  lost: " << a->lostMessageCount() << " / " << e->lostMessageCount() << "\n";
            return 510;
        }
        if (int rc = checkStream("back at once", back, back_end_ms, 1000ms, Gaps::Forbidden))
            return 600 + rc;
        return 0;
    }

    /// Scenario 24: one subscriber of the node stays; others come and go
    /// beside it, as fast as they can, while messages arrive — some stop
    /// in their own first callback.  The one that stays gets everything.
    /// Then a second node, with subscribers that are all receiving, is
    /// destroyed while the stream goes on.
    int runChurn(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_churn", domain);

        Stopwatch clock;
        Stream stays;
        auto keeper = node.createSubscriber<Msg>(topicFor(scenario), [&](const Msg &m) { stays.record(m.seq, clock); });
        comm::MultiThreadedExecutor executor(2);
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });

        std::atomic<int> heard{0};
        int rounds = 0;
        const auto until = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < until)
        {
            std::vector<std::shared_ptr<comm::Subscriber<Msg>>> passing;
            for (int i = 0; i < 4; ++i)
            {
                if (i % 2 == 0)
                {
                    // Stops itself in its first callback.  (A plain pointer:
                    // the handle below outlives every callback, being
                    // stopped before it is dropped.)
                    auto self = std::make_shared<std::atomic<comm::Subscriber<Msg> *>>(nullptr);
                    auto sub = node.createSubscriber<Msg>(topicFor(scenario), [&heard, self](const Msg &)
                                                          {
                                                              heard.fetch_add(1);
                                                              if (auto *s = self->load())
                                                                  s->stop();
                                                          });
                    self->store(sub.get());
                    passing.push_back(std::move(sub));
                }
                else
                {
                    passing.push_back(node.createSubscriber<Msg>(topicFor(scenario),
                                                                 [&heard](const Msg &) { heard.fetch_add(1); }));
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5 + rounds % 20});
            for (auto &p : passing)
                p->stop(); // the self-stopping ones: their own handle keeps them, stopped
            passing.clear();
            ++rounds;
        }
        const int64_t end_ms = clock.ms();

        // A node destroyed with its inbox busy.
        {
            comm::Node doomed("xproc_churn_doomed", domain);
            std::atomic<int> doomed_heard{0};
            std::vector<std::shared_ptr<comm::Subscriber<Msg>>> subs;
            for (int i = 0; i < 3; ++i)
                subs.push_back(doomed.createSubscriber<Msg>(topicFor(scenario),
                                                            [&](const Msg &) { doomed_heard.fetch_add(1); }));
            comm::SingleThreadedExecutor doomed_exec;
            doomed_exec.addNode(doomed);
            doomed_exec.start();
            const auto t0 = std::chrono::steady_clock::now();
            while (doomed_heard.load() < 30 && std::chrono::steady_clock::now() - t0 < 3s)
                std::this_thread::sleep_for(1ms);
            if (doomed_heard.load() < 30)
                return 700;
            // The node goes first; the executor, and the handles, after it.
        }

        executor.stop();
        spin.join();
        node.stop();

        if (rounds < 10 || heard.load() == 0)
        {
            std::cerr << "\n  " << rounds << " rounds, " << heard.load() << " heard\n";
            return 600;
        }
        if (int rc = checkStream("the one that stays", stays, end_ms, duration, Gaps::Forbidden))
            return 100 + rc;
        return 0;
    }

    /// Watch a topic that two publishers (origin 0 and 1) of one process feed.
    /// Origin 1 leaves part-way; origin 0 must keep flowing to the end.
    int runTwoOriginWatcher(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_watch2", domain);

        Stopwatch clock;
        Stream streams[2];
        auto sub = node.createSubscriber<Msg>(
            topicFor(scenario),
            [&](const Msg &m) { streams[m.origin == 0 ? 0 : 1].record(m.seq, clock); });

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        const int64_t end_ms = clock.ms();
        executor.stop();
        spin.join();
        node.stop();

        if (int rc = checkStream("origin 0", streams[0], end_ms, duration, Gaps::Forbidden))
            return 100 + rc;
        // Origin 1 was only there for a while: it must have been heard, intact.
        if (int rc = checkStream("origin 1", streams[1], streams[1].last_rx_ms,
                                 duration / 10, Gaps::Forbidden))
            return 200 + rc;
        return 0;
    }

    /// Watch a topic on which origin 0 publishes steadily while other origins
    /// come and go and flood it.  Origin 0 must arrive complete and in order
    /// to the end; the others must have been heard at all.
    int runSteadyWatcher(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_steady", domain);

        Stopwatch clock;
        Stream steady;
        size_t others = 0;
        auto sub = node.createSubscriber<Msg>(
            topicFor(scenario),
            [&](const Msg &m) {
                if (m.origin == 0)
                    steady.record(m.seq, clock);
                else
                    ++others;
            });

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        const int64_t end_ms = clock.ms();
        executor.stop();
        spin.join();
        node.stop();

        if (int rc = checkStream("origin 0", steady, end_ms, duration, Gaps::Forbidden))
            return 100 + rc;
        if (others == 0)
        {
            std::cerr << "\n  the publishers that come and go were never heard\n";
            return 200;
        }
        return 0;
    }

    /// Subscribe to the topic with the WRONG message type for a while.
    /// Returns how many messages were (wrongly) delivered.
    int runMismatchedSubscriber(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_mismatch", domain);

        std::atomic<int> received{0};
        auto sub = node.createSubscriber<OtherMsg>(
            topicFor(scenario),
            [&](const OtherMsg &) { received.fetch_add(1, std::memory_order_relaxed); });

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        executor.stop();
        spin.join();
        node.stop();
        return received.load();
    }

    /// Receive large messages for a while and check every byte of each one.
    /// @p origins is how many publishers (1 or 2) must have been heard.
    int runBigWatcher(int scenario, milliseconds duration, int origins)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_bigwatch", domain);

        Stopwatch clock;
        size_t count[2] = {0, 0};
        size_t corrupt = 0;
        int64_t last_rx_ms = -1;
        auto sub = node.createSubscriber<BigMsg>(
            topicFor(scenario),
            [&](std::shared_ptr<BigMsg> m) {
                if (!bigIntact(*m))
                    ++corrupt;
                else
                    ++count[m->origin];
                last_rx_ms = clock.ms();
            });

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        const int64_t end_ms = clock.ms();
        executor.stop();
        spin.join();
        node.stop();

        if (corrupt > 0)
        {
            std::cerr << "\n  big watcher: " << corrupt << " corrupted messages ("
                      << count[0] << " + " << count[1] << " intact)\n";
            return 40;
        }
        const size_t min_count = static_cast<size_t>(duration / 200ms);
        for (int o = 0; o < origins; ++o)
        {
            if (count[o] < min_count)
            {
                std::cerr << "\n  big watcher: only " << count[o] << " messages from origin "
                          << o << " (wanted >= " << min_count << ")\n";
                return 41;
            }
        }
        if (end_ms - last_rx_ms > 500)
        {
            std::cerr << "\n  big watcher: stream stalled " << (end_ms - last_rx_ms)
                      << " ms before the end\n";
            return 42;
        }
        return 0;
    }

    /// Subscribe and do nothing else for @p duration: a process to be
    /// killed or frozen.
    template <typename T>
    int runSink(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_sink", domain);
        auto sub = node.createSubscriber<T>(topicFor(scenario), [](const T &) {});

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        executor.stop();
        spin.join();
        node.stop();
        return 0;
    }

    /// Subscribe for @p duration, then unsubscribe and stay on for a while:
    /// the process is there, the subscriber is not.
    template <typename M>
    int runQuitter(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_quitter", domain);
        auto sub = node.createSubscriber<M>(topicFor(scenario), [](const M &) {});

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        sub.reset();
        std::this_thread::sleep_for(1500ms);
        executor.stop();
        spin.join();
        node.stop();
        return 0;
    }

    /// What a subscriber heard, and what the library says it missed.
    struct Accounting
    {
        std::vector<int32_t> seqs;         ///< executor thread only, until it stops
        std::atomic<uint64_t> reported{0}; ///< the sum of on_message_lost's arguments
        std::atomic<size_t>   count{0};    ///< seqs.size(), for other threads
        std::atomic<int32_t>  last{-1};    ///< seqs.back(), for other threads
        int64_t last_rx_ms = -1;
        int64_t end_ms = -1;               ///< when listening stopped, on the same clock

        /// Messages missing between the first and the last heard.
        uint64_t gaps() const
        {
            uint64_t g = 0;
            for (size_t i = 1; i < seqs.size(); ++i)
                if (seqs[i] > seqs[i - 1] + 1)
                    g += static_cast<uint64_t>(seqs[i] - seqs[i - 1] - 1);
            return g;
        }
        bool inOrder() const
        {
            for (size_t i = 1; i < seqs.size(); ++i)
                if (seqs[i] <= seqs[i - 1])
                    return false;
            return true;
        }
    };

    /// Subscribe (@p reliable or not) and record until @p done says so or
    /// @p timeout passes.  Returns the subscriber's lostMessageCount().
    template <typename Done>
    uint64_t runAccountant(int scenario, milliseconds timeout, Accounting &acc, Done &&done)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_accountant", domain);

        comm::SubscriberOptions opts;
        opts.on_message_lost = [&](uint64_t lost) { acc.reported.fetch_add(lost); };

        Stopwatch clock;
        auto sub = node.createSubscriber<Msg>(
            topicFor(scenario),
            [&](const Msg &m) {
                acc.seqs.push_back(m.seq);
                acc.last_rx_ms = clock.ms();
                acc.last.store(m.seq, std::memory_order_relaxed);
                acc.count.store(acc.seqs.size(), std::memory_order_release);
            },
            opts);

        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!done(acc.count.load(std::memory_order_acquire), acc.last.load(std::memory_order_relaxed)) &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        acc.end_ms = clock.ms();
        executor.stop();
        spin.join();
        const uint64_t lost = sub->lostMessageCount();
        node.stop();
        return lost;
    }

    /// Scenario 14's subscriber: all @p count messages, in order, none missing.
    int runFloodReceiver(int scenario, milliseconds timeout, int count)
    {
        Accounting acc;
        acc.seqs.reserve(static_cast<size_t>(count));
        const uint64_t lost = runAccountant(scenario, timeout, acc,
                                            [count](size_t n, int32_t) { return n >= static_cast<size_t>(count); });
        if (acc.seqs.size() != static_cast<size_t>(count) || !acc.inOrder() || acc.seqs.front() != 0)
        {
            std::cerr << "\n  flood receiver: " << acc.seqs.size() << " of " << count << " messages, "
                      << acc.gaps() << " missing, " << (acc.inOrder() ? "in order" : "out of order") << "\n";
            return 50;
        }
        if (lost != 0 || acc.reported.load() != 0)
        {
            std::cerr << "\n  flood receiver: nothing was missing, yet lostMessageCount() = " << lost
                      << " and on_message_lost reported " << acc.reported.load() << "\n";
            return 51;
        }
        return 0;
    }

    /// Scenario 22's subscriber: @p count messages from a publisher that
    /// publishes on two threads at once; nothing is missing, so nothing may be
    /// reported missing.
    int runTwoFloodsReceiver(int scenario, milliseconds timeout, int count)
    {
        Accounting acc;
        acc.seqs.reserve(static_cast<size_t>(count));
        const uint64_t lost = runAccountant(scenario, timeout, acc,
                                            [count](size_t n, int32_t) { return n >= static_cast<size_t>(count); });
        if (acc.seqs.size() != static_cast<size_t>(count))
        {
            std::cerr << "\n  two floods: " << acc.seqs.size() << " of " << count << " messages\n";
            return 50;
        }
        if (lost != 0 || acc.reported.load() != 0)
        {
            std::cerr << "\n  two floods: nothing was missing, yet lostMessageCount() = " << lost
                      << " and on_message_lost reported " << acc.reported.load() << "\n";
            return 51;
        }
        return 0;
    }

    /// Scenario 15's subscriber: messages 0 .. @p count, of which some are
    /// lost; what the library counts must be what is missing.
    int runLossCounter(int scenario, milliseconds timeout, int count)
    {
        Accounting acc;
        acc.seqs.reserve(static_cast<size_t>(count) + 1);
        const uint64_t lost = runAccountant(scenario, timeout, acc,
                                            [count](size_t, int32_t last) { return last == count; });
        if (acc.seqs.empty() || acc.seqs.back() != count)
        {
            std::cerr << "\n  loss counter: the last message (" << count << ") never came\n";
            return 60;
        }
        const uint64_t missing = acc.gaps();
        if (!acc.inOrder() || lost != missing || acc.reported.load() != missing)
        {
            std::cerr << "\n  loss counter: " << missing << " missing by the numbers, lostMessageCount() = " << lost
                      << ", on_message_lost reported " << acc.reported.load() << "\n";
            return 61;
        }
        std::cerr << "\n  (" << missing << " of " << count << " lost on the small ring, all of them counted) ";
        return 0;
    }

    /// Scenario 18's subscriber: frozen part-way (by the parent), it must
    /// have missed messages, count exactly those, and be receiving again
    /// at the end.
    int runFrozenAccountant(int scenario, milliseconds duration)
    {
        Accounting acc;
        acc.seqs.reserve(4096);
        const uint64_t lost = runAccountant(scenario, duration, acc,
                                            [](size_t, int32_t) { return false; });
        const int64_t end_ms = acc.end_ms;
        const uint64_t missing = acc.gaps();
        if (missing == 0)
        {
            std::cerr << "\n  frozen subscriber: nothing missing (" << acc.seqs.size() << " messages)\n";
            return 70;
        }
        if (!acc.inOrder() || lost != missing || acc.reported.load() != missing)
        {
            std::cerr << "\n  frozen subscriber: " << missing << " missing by the numbers, lostMessageCount() = " << lost
                      << ", on_message_lost reported " << acc.reported.load() << "\n";
            return 71;
        }
        if (end_ms - acc.last_rx_ms > 500)
        {
            std::cerr << "\n  frozen subscriber: stream did not resume (" << (end_ms - acc.last_rx_ms)
                      << " ms silent at the end)\n";
            return 72;
        }
        return 0;
    }

    // ── Publisher roles ─────────────────────────────────────────────────────

    /// Until @p pub has @p n subscribers in other processes, at most @p within.
    template <typename Pub>
    bool waitForSubscribers(const Pub &pub, size_t n, milliseconds within)
    {
        const auto deadline = std::chrono::steady_clock::now() + within;
        while (pub.interProcessSubscriberCount() < n)
        {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(10ms);
        }
        return true;
    }

    /// The most subscribers a publisher counted while it ran.
    struct Audience
    {
        size_t in_process = 0;
        size_t in_others = 0;
    };

    /// Publish until @p keep_going returns false.
    template <typename KeepGoing>
    void runPublisher(int scenario, KeepGoing &&keep_going, Audience *audience = nullptr)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_pub", domain);
        auto pub = node.createPublisher<Msg>(topicFor(scenario));

        int32_t seq = 0;
        while (keep_going())
        {
            Msg m{};
            m.seq = seq++;
            pub->publish(m);
            if (audience)
            {
                audience->in_process = std::max(audience->in_process, pub->intraProcessSubscriberCount());
                audience->in_others = std::max(audience->in_others, pub->interProcessSubscriberCount());
            }
            std::this_thread::sleep_for(kPublishPeriod);
        }
        node.stop();
    }

    /// Same, but every message is built in place through loan().
    template <typename KeepGoing>
    void runLoanPublisher(int scenario, KeepGoing &&keep_going)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_loanpub", domain);
        auto pub = node.createPublisher<Msg>(topicFor(scenario));

        int32_t seq = 0;
        while (keep_going())
        {
            if (auto loan = pub->loan())
            {
                loan->seq = seq++;
                loan->origin = 0;
                pub->publish(std::move(loan));
            }
            std::this_thread::sleep_for(kPublishPeriod);
        }
        node.stop();
    }

    /// Two publishers on the topic, each in its own Node, both in this
    /// process.  The second one (and its node) is destroyed when
    /// @p drop_second becomes true.
    void runTwoPublishers(int scenario, const std::atomic<bool> &drop_second,
                          const std::atomic<bool> &done)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node_a("xproc_pub_a", domain);
        auto node_b = std::make_unique<comm::Node>("xproc_pub_b", domain);
        auto pub_a = node_a.createPublisher<Msg>(topicFor(scenario));
        auto pub_b = node_b->createPublisher<Msg>(topicFor(scenario));

        int32_t seq_a = 0, seq_b = 0;
        while (!done.load())
        {
            Msg m{};
            m.origin = 0;
            m.seq = seq_a++;
            pub_a->publish(m);

            if (pub_b && drop_second.load())
            {
                pub_b.reset();
                node_b.reset();
            }
            else if (pub_b)
            {
                m.origin = 1;
                m.seq = seq_b++;
                pub_b->publish(m);
            }
            std::this_thread::sleep_for(kPublishPeriod);
        }
        node_a.stop();
    }

    /// Origin 0 publishes steadily.  Next to it, node after node is created,
    /// has its publisher flooded by a thread of its own, and is destroyed
    /// under that thread, which carries on through the handle it holds for a
    /// while.  The node's memory is overwritten as it goes, so that whoever
    /// still reaches for it does not get away with it.
    /// Returns how many nodes went that way.
    int runPublishersLosingTheirNodes(int scenario, const std::atomic<bool> &done)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node steady_node("xproc_pub_steady", domain);
        auto steady = steady_node.createPublisher<Msg>(topicFor(scenario));

        std::thread churn_thread;
        std::atomic<int> churned{0};
        churn_thread = std::thread([&] {
            alignas(comm::Node) static unsigned char memory[sizeof(comm::Node)];
            int32_t origin = 1;
            while (!done.load())
            {
                auto *node = new (memory) comm::Node("xproc_pub_doomed", domain);
                auto pub = node->createPublisher<Msg>(topicFor(scenario));

                std::atomic<bool> feeding{true};
                std::thread feeder([&, pub] {
                    Msg m{};
                    m.origin = origin;
                    while (feeding.load())
                    {
                        ++m.seq;
                        pub->publish(m);
                        std::this_thread::yield();
                    }
                });

                std::this_thread::sleep_for(40ms);
                node->~Node();
                std::memset(memory, 0xDD, sizeof(memory));
                std::this_thread::sleep_for(10ms); // publish() through a publisher whose node is gone
                feeding.store(false);
                feeder.join();
                pub.reset();
                ++origin;
                churned.fetch_add(1);
            }
        });

        int32_t seq = 0;
        while (!done.load())
        {
            Msg m{};
            m.origin = 0;
            m.seq = seq++;
            steady->publish(m);
            std::this_thread::sleep_for(kPublishPeriod);
        }
        churn_thread.join();
        steady_node.stop();
        return churned.load();
    }

    /// Publish large messages tagged with @p origin until @p keep_going returns false.
    template <typename KeepGoing>
    void runBigPublisher(int scenario, uint32_t origin, const comm::PublisherOptions &opts,
                         KeepGoing &&keep_going)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_bigpub", domain);
        auto pub = node.createPublisher<BigMsg>(topicFor(scenario), opts);

        auto msg = std::make_unique<BigMsg>();
        int32_t seq = 0;
        while (keep_going())
        {
            // Alternate the two ways of publishing: a finished message, and
            // one filled in place through loan().
            if (seq % 2 == 0)
            {
                fillBig(*msg, origin, seq);
                pub->publish(*msg);
            }
            else if (auto loan = pub->loan())
            {
                fillBig(*loan, origin, seq);
                pub->publish(std::move(loan));
            }
            ++seq;
            std::this_thread::sleep_for(kBigPublishPeriod);
        }
        node.stop();
    }

    // ── Process plumbing ────────────────────────────────────────────────────

    /// Run this executable again as `<exe> <role> <scenario> <arg> <arg2>`;
    /// returns its exit code.
    int runChild(const std::string &exe, const char *role, int scenario,
                 int arg = 0, int arg2 = 0)
    {
        std::string cmd = "\"" + exe + "\" " + role + " " + std::to_string(scenario) +
                          " " + std::to_string(arg) + " " + std::to_string(arg2);
#ifdef _WIN32
        cmd = "\"" + cmd + "\""; // cmd.exe strips one outer pair of quotes
#endif
        return std::system(cmd.c_str());
    }

    /// What a CountedMsg carries: more than a subscriber keeps as bytes for
    /// the thread that takes it (detail::FramePool::kMaxFrame).  Up to that
    /// size every subscriber reads the message for itself, from bytes they
    /// share, on its own executor thread, which is deliberate (FramePool.hpp says why); a
    /// larger one is read once where it arrives, and the message shared.
    std::string noteOf(int32_t seq) { return std::string(8000, static_cast<char>('a' + seq % 26)); }

    /// Three subscribers of one node on a message that counts how often it
    /// is read from bytes (scenario 25).
    int runDecodeOnce(int scenario, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("xproc_decode", domain);
        std::atomic<int> got[3] = {};
        std::atomic<int> wrong{0};
        std::vector<std::shared_ptr<comm::Subscriber<CountedMsg>>> subs;
        for (int i = 0; i < 3; ++i)
            subs.push_back(node.createSubscriber<CountedMsg>(topicFor(scenario), [&, i](const CountedMsg &m)
                                                             {
                                                                 got[i].fetch_add(1);
                                                                 if (m.note != noteOf(m.seq))
                                                                     wrong.fetch_add(1);
                                                             }));
        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        std::thread spin([&] { executor.spin(); });
        std::this_thread::sleep_for(duration);
        executor.stop();
        spin.join();
        node.stop();

        const int a = got[0].load(), b = got[1].load(), c = got[2].load();
        const int most = std::max({a, b, c}), least = std::min({a, b, c});
        const int decoded = g_decoded.load();
        const int expected = static_cast<int>(duration / kPublishPeriod);
        // Only that messages arrive at all: the publisher's 5 ms sleep is a
        // whole timer tick (15.6 ms) on Windows unless something in the system
        // has asked for a finer one, so it may send a third of `expected`.
        if (least < expected / 8)
        {
            std::cerr << "\n  received " << a << ", " << b << ", " << c << " of about " << expected << "\n";
            return 10;
        }
        if (wrong.load() != 0)
            return 11;
        // One reading per message that arrived, whoever it was for.  (The
        // three are found one after the other, so the first few messages
        // may have gone to fewer of them: the one that got the most got all
        // — but for one or two that arrived as the executor stopped, read
        // and never taken.)
        if (decoded < most || decoded > most + 2)
        {
            std::cerr << "\n  decoded " << decoded << " times for " << a << " + " << b << " + " << c
                      << " deliveries\n";
            return 12;
        }
        return 0;
    }

    int childMain(const std::string &role, int scenario, int arg, int arg2)
    {
        const milliseconds duration{arg};
        const auto until = std::chrono::steady_clock::now() + duration;
        auto timeLeft = [&] { return std::chrono::steady_clock::now() < until; };

        if (role == "watch")
            return runWatcher(scenario, duration, Gaps::Forbidden);
        if (role == "watchgap")
            return runWatcher(scenario, duration, Gaps::Required);
        if (role == "watchany")
            return runWatcher(scenario, duration, Gaps::Allowed);
        if (role == "twosubs")
            return runTwoSubscribers(scenario, duration);
        if (role == "sharednode")
            return runSharedNode(scenario, duration);
        if (role == "churn")
            return runChurn(scenario, duration);
        if (role == "decodeonce")
            return runDecodeOnce(scenario, duration);
        if (role == "watch2")
            return runTwoOriginWatcher(scenario, duration);
        if (role == "watchsteady")
            return runSteadyWatcher(scenario, duration);
        if (role == "bigwatch")
            return runBigWatcher(scenario, duration, arg2);
        if (role == "mismatch")
            return runMismatchedSubscriber(scenario, duration) == 0 ? 0 : 20;
        if (role == "flood")
            return runFloodReceiver(scenario, duration, arg2);
        if (role == "twofloods")
            return runTwoFloodsReceiver(scenario, duration, arg2);
        if (role == "losscount")
            return runLossCounter(scenario, duration, arg2);
        if (role == "frozen")
            return runFrozenAccountant(scenario, duration);
        if (role == "sink")
            return runSink<Msg>(scenario, duration);
        if (role == "quitter")
            return runQuitter<Msg>(scenario, duration);
        if (role == "bigquitter")
            return runQuitter<BigMsg>(scenario, duration);
        if (role == "bigsink")
            return runSink<BigMsg>(scenario, duration);
        if (role == "sub")
            return runSubscriber<comm::SingleThreadedExecutor>(scenario) >= kWanted ? 0 : 1;
        if (role == "subseq")
            return runSubscriber<comm::SeqOrderedExecutor>(scenario) >= kWanted ? 0 : 1;

        if (role == "pub")
        {
            runPublisher(scenario, timeLeft);
            return 0;
        }
        if (role == "loanpub")
        {
            runLoanPublisher(scenario, timeLeft);
            return 0;
        }
        if (role == "bigpub")
        {
            runBigPublisher(scenario, static_cast<uint32_t>(arg2), {}, timeLeft);
            return 0;
        }
        return 2;
    }

    /// Freeze / thaw every thread of another process, as a debugger does.
    bool setProcessStopped(uint32_t pid, bool stopped)
    {
#ifdef _WIN32
        using NtCall = LONG(NTAPI *)(HANDLE);
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        auto call = reinterpret_cast<NtCall>(reinterpret_cast<void *>(
            GetProcAddress(ntdll, stopped ? "NtSuspendProcess" : "NtResumeProcess")));
        HANDLE process = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, pid);
        if (!call || !process)
            return false;
        const bool ok = call(process) >= 0;
        CloseHandle(process);
        return ok;
#else
        return kill(static_cast<pid_t>(pid), stopped ? SIGSTOP : SIGCONT) == 0;
#endif
    }

    /// End another process at once, as a crash does: no clean-up of its own.
    bool killProcess(uint32_t pid)
    {
#ifdef _WIN32
        HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (!process)
            return false;
        const bool ok = TerminateProcess(process, 9) != 0;
        CloseHandle(process);
        return ok;
#else
        return kill(static_cast<pid_t>(pid), SIGKILL) == 0;
#endif
    }

    /// PID of the (single) other process subscribed to @p scenario's topic,
    /// or 0 if none shows up in time.
    uint32_t waitForSubscriberPid(comm::discovery::ShmRegistry &registry, int scenario)
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            for (auto &ep : registry.lookup(topicFor(scenario), comm::discovery::Role::Subscriber))
                if (ep.id.process.pid != comm::platform::currentPid())
                    return ep.id.process.pid;
            std::this_thread::sleep_for(10ms);
        }
        return 0;
    }

    int failures = 0;

    void report(bool ok, const std::string &detail = {})
    {
        if (ok)
            std::cout << "OK\n";
        else
        {
            std::cout << "FAIL (" << detail << ")\n";
            ++failures;
        }
    }
} // namespace

int main(int argc, char **argv)
{
    if (argc == 5)
    {
        // A child that hangs must not hang the whole suite.
        std::thread([] {
            std::this_thread::sleep_for(30s);
            std::cerr << "\n  child watchdog: still running after 30 s, aborting\n";
            std::_Exit(99);
        }).detach();
        return childMain(argv[1], std::atoi(argv[2]), std::atoi(argv[3]), std::atoi(argv[4]));
    }

    std::cout << "=== Cross-process SHM pub/sub ===\n";
    const std::string exe = argv[0];
    const int child_publish_ms = static_cast<int>(milliseconds{kChildPublishTime}.count());

    // ── Scenario 1: subscriber first, publisher joins from another process ──
    {
        std::cout << "[1] subscriber first, publisher process joins ... " << std::flush;
        std::thread child([&] { runChild(exe, "pub", 1, child_publish_ms); });
        int received = runSubscriber<comm::SingleThreadedExecutor>(1);
        child.join();
        report(received >= kWanted, "received " + std::to_string(received) +
                                        ", wanted " + std::to_string(kWanted));
    }

    // ── Scenario 2: publisher first, subscriber joins from another process ──
    {
        std::cout << "[2] publisher first, subscriber process joins ... " << std::flush;
        std::atomic<bool> done{false};
        Audience audience;
        std::thread publisher([&] { runPublisher(2, [&] { return !done.load(); }, &audience); });

        std::this_thread::sleep_for(200ms); // let the publisher register first
        int rc = runChild(exe, "sub", 2);
        done.store(true);
        publisher.join();
        report(rc == 0 && audience.in_others == 1 && audience.in_process == 0,
               "subscriber process exit code " + std::to_string(rc) + "; the publisher counted " +
                   std::to_string(audience.in_others) + " subscriber in another process, " +
                   std::to_string(audience.in_process) + " in its own");
    }

    // ── Scenario 3: one publisher, two subscriber processes ──
    // Subscriber A runs the whole time; subscriber B joins while A is
    // receiving and leaves before A is done.  Neither event may disturb A.
    {
        std::cout << "[3] one publisher, two subscriber processes (join + leave) ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runPublisher(3, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        int rc_a = -1;
        std::thread sub_a([&] { rc_a = runChild(exe, "watch", 3, 4000); });
        std::this_thread::sleep_for(1000ms);
        int rc_b = runChild(exe, "watch", 3, 1500);
        sub_a.join();
        done.store(true);
        publisher.join();
        report(rc_a == 0 && rc_b == 0, "subscriber A exit code " + std::to_string(rc_a) +
                                           ", subscriber B exit code " + std::to_string(rc_b));
    }

    // ── Scenario 4: same topic, different message type ──
    // A subscriber process that uses another type must not be connected: it
    // would reinterpret our bytes as its own struct.  A correctly typed
    // subscriber on the same topic keeps working alongside it.
    {
        std::cout << "[4] subscriber with a different message type is not connected ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runPublisher(4, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        int rc_good = -1;
        std::thread good([&] { rc_good = runChild(exe, "watch", 4, 1500); });
        int rc_wrong = runChild(exe, "mismatch", 4, 1500);
        good.join();
        done.store(true);
        publisher.join();
        report(rc_wrong == 0 && rc_good == 0,
               "mismatched subscriber exit code " + std::to_string(rc_wrong) +
                   ", matching subscriber exit code " + std::to_string(rc_good));
    }

    // ── Scenario 5: two subscribers in one process ──
    // Both must receive every message, and one leaving must not cut off the other.
    {
        std::cout << "[5] two subscribers in one process, one leaves ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runPublisher(5, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        int rc = runChild(exe, "twosubs", 5, 3000);
        done.store(true);
        publisher.join();
        report(rc == 0, "subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 6: two publishers in one process ──
    // The subscriber hears both; when one is destroyed the other keeps flowing.
    {
        std::cout << "[6] two publishers in one process, one leaves ... " << std::flush;
        std::atomic<bool> drop_second{false};
        std::atomic<bool> done{false};
        std::thread publishers([&] { runTwoPublishers(6, drop_second, done); });
        std::this_thread::sleep_for(200ms);

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "watch2", 6, 3000); });
        std::this_thread::sleep_for(1500ms);
        drop_second.store(true);
        child.join();
        done.store(true);
        publishers.join();
        report(rc == 0, "subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 7: ordered executor joins a stream already under way ──
    // The publisher has been numbering messages for someone else; a
    // SeqOrderedExecutor on the late subscriber must still deliver.
    {
        std::cout << "[7] SeqOrderedExecutor subscriber joins late ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runPublisher(7, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        int rc_first = -1;
        std::thread first([&] { rc_first = runChild(exe, "watch", 7, 2500); });
        std::this_thread::sleep_for(800ms);
        int rc_late = runChild(exe, "subseq", 7);
        first.join();
        done.store(true);
        publisher.join();
        report(rc_first == 0 && rc_late == 0,
               "first subscriber exit code " + std::to_string(rc_first) +
                   ", late ordered subscriber exit code " + std::to_string(rc_late));
    }

    // ── Scenario 8: message larger than a ring slot, one subscriber process ──
    {
        std::cout << "[8] messages larger than a ring slot, one subscriber ... " << std::flush;
        comm::PublisherOptions opts;
        opts.shm.ring_slot_size = 64 * 1024; // a quarter of the message
        std::atomic<bool> done{false};
        std::thread publisher([&] { runBigPublisher(8, 0, opts, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        int rc = runChild(exe, "bigwatch", 8, 2000, /*origins=*/1);
        done.store(true);
        publisher.join();
        report(rc == 0, "subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 9: large messages, 2 publisher processes x 2 subscriber processes ──
    // Each publisher has its own data pool; a subscriber must read each
    // message from the pool of the publisher that sent it.
    {
        std::cout << "[9] large messages, two publishers x two subscribers ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runBigPublisher(9, 0, {}, [&] { return !done.load(); }); });
        std::thread other_publisher([&] { runChild(exe, "bigpub", 9, 4000, /*origin=*/1); });
        std::this_thread::sleep_for(500ms);

        int rc_a = -1;
        std::thread sub_a([&] { rc_a = runChild(exe, "bigwatch", 9, 2500, /*origins=*/2); });
        int rc_b = runChild(exe, "bigwatch", 9, 2500, /*origins=*/2);
        sub_a.join();
        other_publisher.join();
        done.store(true);
        publisher.join();
        report(rc_a == 0 && rc_b == 0, "subscriber A exit code " + std::to_string(rc_a) +
                                           ", subscriber B exit code " + std::to_string(rc_b));
    }

    // ── Scenario 10: a reclaimed registration comes back ──
    // We remove the subscriber process's registry entries behind its back, as
    // the garbage collector does to a process it believes dead.  The process
    // must notice, register again, and the stream must resume.
    {
        std::cout << "[10] process re-registers after its entries were reclaimed ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runPublisher(10, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "watchany", 10, 5000); });

        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(10)));
        const uint32_t child_pid = waitForSubscriberPid(registry, 10);
        bool gone = false, back = false;
        if (child_pid != 0)
        {
            std::this_thread::sleep_for(1500ms); // let the stream get going
            registry.withdrawAll(child_pid);
            gone = registry.lookup(topicFor(10), comm::discovery::Role::Subscriber).empty();
            back = waitForSubscriberPid(registry, 10) == child_pid;
        }
        child.join();
        done.store(true);
        publisher.join();

        // Whether any message was lost on the way depends on how quickly the
        // process noticed; what matters is that it is registered again and
        // still receiving at the end.
        report(gone && back && rc == 0,
               child_pid == 0 ? std::string("subscriber never registered")
               : !gone        ? std::string("could not reclaim the subscriber's entries")
               : !back        ? std::string("subscriber did not register again")
                              : "subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 11: loan() ──
    {
        std::cout << "[11] messages published through loan() ... " << std::flush;
        std::thread child([&] { runChild(exe, "loanpub", 11, 3500); });
        std::this_thread::sleep_for(700ms);
        int rc = runWatcher(11, 2000ms, Gaps::Forbidden);
        child.join();
        report(rc == 0, "stream check code " + std::to_string(rc));
    }

    // ── Scenario 12: a stopped process is not a dead process ──
    // The subscriber process is frozen for longer than the stale-entry timeout
    // (what a breakpoint does).  Nobody may conclude it is gone: we must see
    // no EndpointLost for it, and its stream must pick up when it is thawed.
    {
        std::cout << "[12] process stopped for 7 s keeps its connections ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runPublisher(12, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        std::atomic<int> lost{0};
        auto &discovery = *expectOk(comm::discovery::DiscoveryService::getInstance(domainFor(12)));
        const uint64_t listener = discovery.addListener(
            topicFor(12), [&](const comm::discovery::DiscoveryEvent &ev) {
                if (ev.type == comm::discovery::DiscoveryEventType::EndpointLost)
                    lost.fetch_add(1);
            });

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "watchgap", 12, 10500); });

        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(12)));
        const uint32_t child_pid = waitForSubscriberPid(registry, 12);
        bool stopped = false;
        int lost_while_stopped = -1;
        if (child_pid != 0)
        {
            std::this_thread::sleep_for(1000ms); // let the stream get going
            stopped = setProcessStopped(child_pid, true);
            std::this_thread::sleep_for(7000ms);
            lost_while_stopped = lost.load();
            setProcessStopped(child_pid, false);
        }
        child.join();
        discovery.removeListener(listener);
        done.store(true);
        publisher.join();

        report(stopped && lost_while_stopped == 0 && rc == 0,
               child_pid == 0 ? std::string("subscriber never registered")
               : !stopped     ? std::string("could not stop the subscriber process")
                              : "EndpointLost events while stopped: " + std::to_string(lost_while_stopped) +
                                    ", subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 13: publisher nodes destroyed under a publishing thread ──
    // stop() of a publisher has to wait for the publish() that is sending to
    // another process, and the handle must be harmless afterwards.  A
    // publisher of another node, and the subscriber process, must not notice.
    {
        std::cout << "[13] publisher nodes destroyed while their publishers send ... " << std::flush;
        std::atomic<bool> done{false};
        int churned = 0;
        std::thread publishers([&] { churned = runPublishersLosingTheirNodes(13, done); });
        std::this_thread::sleep_for(200ms);

        const int rc = runChild(exe, "watchsteady", 13, 3000);
        done.store(true);
        publishers.join();
        report(rc == 0 && churned >= 10, "subscriber process exit code " + std::to_string(rc) + ", " +
                                             std::to_string(churned) + " nodes destroyed");
    }

    comm::PublisherOptions reliable;
    reliable.qos.reliability = comm::Reliability::Reliable;

    // ── Scenario 14: a Reliable flood arrives complete ──
    // As fast as publish() goes: the subscriber's ring fills again and again,
    // and every time the publisher has to wait for the reader to make room.
    {
        std::cout << "[14] Reliable flood to another process arrives complete ... " << std::flush;
        constexpr int kFlood = 100'000;
        comm::Domain domain(domainFor(14));
        comm::Node node("xproc_flood", domain);
        auto pub = node.createPublisher<Msg>(topicFor(14), reliable);

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "flood", 14, 20000, kFlood); });
        const bool found = waitForSubscribers(*pub, 1, 5000ms);
        Stopwatch clock;
        for (int i = 0; found && i < kFlood; ++i)
        {
            Msg m{};
            m.seq = i;
            pub->publish(m);
        }
        const int64_t flood_ms = clock.ms();
        child.join();
        node.stop();
        report(found && rc == 0, !found ? std::string("the subscriber process never showed up")
                                        : "subscriber process exit code " + std::to_string(rc) + " (flood took " +
                                              std::to_string(flood_ms) + " ms)");
    }

    // ── Scenario 15: BestEffort losses are counted exactly ──
    // A ring of four slots cannot keep up with a flood: messages are lost.
    // The subscriber counts the gaps in the numbers it got; the library must
    // have counted the same.  One last message, after a pause, makes the
    // gaps at the end of the flood visible.
    {
        std::cout << "[15] BestEffort losses on a small ring are counted exactly ... " << std::flush;
        constexpr int kFlood = 100'000;
        comm::PublisherOptions opts;
        opts.shm.ring_slot_count = 4;
        opts.shm.ring_slot_size = 4096;
        comm::Domain domain(domainFor(15));
        comm::Node node("xproc_lossy", domain);
        auto pub = node.createPublisher<Msg>(topicFor(15), opts);

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "losscount", 15, 20000, kFlood); });
        const bool found = waitForSubscribers(*pub, 1, 5000ms);
        std::this_thread::sleep_for(300ms); // the subscriber's side of the ring is open
        for (int i = 0; found && i < kFlood; ++i)
        {
            Msg m{};
            m.seq = i;
            pub->publish(m);
        }
        std::this_thread::sleep_for(300ms); // the ring drains
        Msg last{};
        last.seq = kFlood;
        pub->publish(last);
        child.join();
        node.stop();
        report(found && rc == 0, !found ? std::string("the subscriber process never showed up")
                                        : "subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 16: a killed subscriber does not stall a Reliable publisher ──
    // Its ring fills up and nobody will ever empty it.  The publisher must
    // notice the process is gone the first time it waits for it — not wait
    // out max_blocking_time on every message until discovery's garbage
    // collector comes round seconds later.
    {
        std::cout << "[16] Reliable publisher, subscriber process killed: no stall ... " << std::flush;
        comm::Domain domain(domainFor(16));
        comm::Node node("xproc_victim_pub", domain);
        auto pub = node.createPublisher<Msg>(topicFor(16), reliable);

        int32_t seq = 0;
        auto publishOne = [&] {
            Msg m{};
            m.seq = seq++;
            pub->publish(m);
        };

        std::thread child([&] { runChild(exe, "sink", 16, 20000); });
        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(16)));
        const uint32_t child_pid = waitForSubscriberPid(registry, 16);
        const bool found = child_pid != 0 && waitForSubscribers(*pub, 1, 5000ms);
        for (int i = 0; found && i < 50; ++i) // a stream under way
        {
            publishOne();
            std::this_thread::sleep_for(kPublishPeriod);
        }
        const bool killed = found && killProcess(child_pid);
        child.join();

        Stopwatch clock;
        int64_t longest_ms = 0;
        for (int i = 0; killed && i < 300; ++i)
        {
            const int64_t t0 = clock.ms();
            publishOne();
            longest_ms = std::max(longest_ms, clock.ms() - t0);
        }
        const int64_t total_ms = clock.ms();
        const size_t left = pub->interProcessSubscriberCount();
        node.stop();
        report(killed && total_ms < 1000 && left == 0,
               !found    ? std::string("the subscriber process never showed up")
               : !killed ? std::string("could not kill the subscriber process")
                         : "300 messages after the kill took " + std::to_string(total_ms) + " ms (longest " +
                               std::to_string(longest_ms) + " ms); subscribers left: " + std::to_string(left));
    }

    // ── Scenario 17: a killed subscriber's share of the data pool comes back ──
    // Messages bigger than a ring slot go through the data pool, and each
    // unread one in a ring holds a block of it.  The pool here holds only a
    // few; the killed subscriber's ring would keep them for ever, and the
    // next subscriber would get nothing.
    {
        std::cout << "[17] what a killed subscriber held of the data pool is given back ... " << std::flush;
        comm::PublisherOptions opts = reliable;
        opts.shm.ring_slot_size = 64 * 1024;       // the messages do not fit a slot
        opts.shm.pool_size = 2 * 1024 * 1024;  // a handful of them
        std::atomic<bool> done{false};
        std::thread publisher([&] { runBigPublisher(17, 0, opts, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);

        std::thread victim([&] { runChild(exe, "bigsink", 17, 20000); });
        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(17)));
        const uint32_t victim_pid = waitForSubscriberPid(registry, 17);
        std::this_thread::sleep_for(800ms); // its ring and the pool in use
        const bool killed = victim_pid != 0 && killProcess(victim_pid);
        victim.join();

        const int rc = killed ? runChild(exe, "bigwatch", 17, 2500, /*origins=*/1) : -1;
        done.store(true);
        publisher.join();
        report(killed && rc == 0, victim_pid == 0 ? std::string("the first subscriber never registered")
                                  : !killed        ? std::string("could not kill the first subscriber")
                                                   : "second subscriber exit code " + std::to_string(rc));
    }

    // ── Scenario 18: a frozen subscriber holds a Reliable publisher up once ──
    // Its process is there but takes nothing (a breakpoint).  The publisher
    // waits max_blocking_time for it once, then skips it without waiting
    // until it has room again.  The subscriber, thawed, must find out how
    // much it missed.  Frozen a second time, it is waited for once more —
    // and the publisher reports each of the two stalls.
    {
        std::cout << "[18] frozen subscriber, twice: one wait each, then skipped; reported each time ... "
                  << std::flush;
        comm::PublisherOptions opts = reliable;
        opts.qos.max_blocking_time = 300ms;
        comm::Domain domain(domainFor(18));
        comm::Node node("xproc_patient_pub", domain);
        auto pub = node.createPublisher<Msg>(topicFor(18), opts);

        std::atomic<int> stall_reports{0};
        auto previous = comm::setDiagnosticHandler([&](const comm::Diagnostic &d) {
            if (d.code == comm::DiagnosticCode::SubscriberStalled)
                stall_reports.fetch_add(1);
            else
                comm::printDiagnostic(d);
        });

        std::atomic<bool> done{false};
        int64_t longest_ms = 0;
        int slow = 0; // publish() calls over 100 ms
        std::thread publisher([&] {
            Stopwatch clock;
            int32_t seq = 0;
            while (!done.load())
            {
                Msg m{};
                m.seq = seq++;
                const int64_t t0 = clock.ms();
                pub->publish(m);
                const int64_t took = clock.ms() - t0;
                longest_ms = std::max(longest_ms, took);
                slow += took > 100 ? 1 : 0;
                std::this_thread::sleep_for(kPublishPeriod);
            }
        });

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "frozen", 18, 7000); });
        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(18)));
        const uint32_t child_pid = waitForSubscriberPid(registry, 18);
        bool stopped = false;
        if (child_pid != 0)
        {
            std::this_thread::sleep_for(1500ms); // the stream under way
            stopped = setProcessStopped(child_pid, true);
            std::this_thread::sleep_for(1500ms);
            setProcessStopped(child_pid, false);
            std::this_thread::sleep_for(1000ms); // it has room again
            stopped = setProcessStopped(child_pid, true) && stopped;
            std::this_thread::sleep_for(1000ms);
            setProcessStopped(child_pid, false);
        }
        child.join();
        done.store(true);
        publisher.join();
        node.stop();
        comm::setDiagnosticHandler(std::move(previous));
        report(stopped && rc == 0 && slow >= 2 && slow <= 4 && longest_ms < 1000 && stall_reports.load() == 2,
               child_pid == 0 ? std::string("subscriber never registered")
               : !stopped     ? std::string("could not stop the subscriber process")
                              : "subscriber exit code " + std::to_string(rc) + "; " + std::to_string(slow) +
                                    " publish() calls over 100 ms, longest " + std::to_string(longest_ms) + " ms; " +
                                    std::to_string(stall_reports.load()) + " stall reports");
    }

    // ── Scenario 19: a subscriber that unsubscribes does not hold a flood up ──
    // It stops reading before it withdraws, and the publisher, flooding, may
    // fill its ring in between.  The process is still there, so the
    // publisher would wait for it — but not once discovery says it went.
    {
        std::cout << "[19] subscriber unsubscribes under a Reliable flood: no wait for it ... " << std::flush;
        comm::Domain domain(domainFor(19));
        comm::Node node("xproc_flood_pub", domain);
        auto pub = node.createPublisher<Msg>(topicFor(19), reliable);

        std::thread child([&] { runChild(exe, "quitter", 19, 800); });
        const bool found = waitForSubscribers(*pub, 1, 5000ms);
        Stopwatch clock;
        int64_t longest_ms = 0;
        int32_t seq = 0;
        while (found && clock.ms() < 2000)
        {
            Msg m{};
            m.seq = seq++;
            const int64_t t0 = clock.ms();
            pub->publish(m);
            longest_ms = std::max(longest_ms, clock.ms() - t0);
        }
        const size_t left = pub->interProcessSubscriberCount();
        child.join();
        node.stop();
        report(found && longest_ms < 1000 && left == 0,
               !found ? std::string("the subscriber process never showed up")
                      : "longest publish() " + std::to_string(longest_ms) + " ms; subscribers left: " +
                            std::to_string(left));
    }

    // ── Scenario 20: a subscriber leaves a publisher that has gone quiet ──
    // The publisher sends from its own copy of the subscriber list, brought
    // up to date as it sends.  One that leaves while nothing is being sent
    // must still be let go of at once: its ring closed and its name free —
    // the same subscriber, back after its entry was reclaimed, gets a ring
    // of that name again (scenario 10).
    {
        std::cout << "[20] subscriber leaves a quiet publisher: its ring goes at once ... " << std::flush;
        comm::Domain domain(domainFor(20));
        comm::Node node("xproc_quiet_pub", domain);
        auto pub = node.createPublisher<Msg>(topicFor(20));
        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(20)));

        std::thread child([&] { runChild(exe, "quitter", 20, 1500); });
        const bool found = waitForSubscribers(*pub, 1, 5000ms);

        // The ring's name, from both ends as the registry lists them.
        std::string ring;
        const uint32_t self = comm::platform::currentPid();
        for (const auto &p : registry.lookup(topicFor(20), comm::discovery::Role::Publisher))
            for (const auto &s : registry.lookup(topicFor(20), comm::discovery::Role::Subscriber))
                if (p.id.process.pid == self && s.id.process.pid != self)
                    ring = comm::transport::shmRingName(domainFor(20), comm::detail::fnv1a_64(topicFor(20)),
                                                        p.id.process, p.id.index, s.id.process.pid, s.node,
                                                        comm::codec::choose(p.encodings, s.encodings, true).value());
        auto ringThere = [&]
        {
            auto r = comm::transport::ShmRingReader::open(ring);
            return r && !r->closed();
        };

        // A few messages, then nothing more while the subscriber leaves.
        for (int32_t seq = 0; seq < 20; ++seq)
        {
            Msg m{};
            m.seq = seq;
            pub->publish(m);
            std::this_thread::sleep_for(kPublishPeriod);
        }
        const bool there = !ring.empty() && ringThere();

        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (pub->interProcessSubscriberCount() > 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        const bool left = pub->interProcessSubscriberCount() == 0;
        // Let go of right after it is counted out: allow a moment, not a message.
        Stopwatch clock;
        while (ringThere() && clock.ms() < 500)
            std::this_thread::sleep_for(5ms);
        const bool gone = !ringThere();

        child.join();
        node.stop();
        report(found && there && left && gone,
               !found   ? std::string("the subscriber process never showed up")
               : !there ? "its ring was not found (" + ring + ")"
               : !left  ? std::string("the subscriber was never counted out")
                        : std::string("its ring was still open 500 ms after it left"));
    }

    // ── Scenario 21: subscribers that unsubscribe give back their share of the pool ──
    // Large messages lie in the publisher's data pool, each unread one in a
    // ring holding a block.  A subscriber that unsubscribes (its process stays)
    // stops reading before the publisher hears of it; what the publisher
    // writes to its ring meanwhile was never given back — only a subscriber
    // whose process had ended was — and every such subscriber left the pool
    // a little fuller, for good.
    {
        std::cout << "[21] subscribers that unsubscribe give back what they held of the data pool ... "
                  << std::flush;
        comm::PublisherOptions opts;
        opts.shm.ring_slot_size = 64 * 1024;          // the messages do not fit a slot
        opts.shm.pool_size = 16 * 1024 * 1024;
        comm::Domain domain(domainFor(21));
        comm::Node node("xproc_pool_pub", domain);
        auto pub = node.createPublisher<BigMsg>(topicFor(21), opts);
        std::atomic<bool> done{false};
        std::thread publishing([&] {
            auto msg = std::make_unique<BigMsg>();
            int32_t seq = 0;
            while (!done.load())
            {
                fillBig(*msg, 0, seq++);
                pub->publish(*msg); // as fast as it goes: the rings are seldom empty
            }
        });
        // Three subscribers: each unsubscribes after 800 ms while messages
        // flow, and its process stays on 1.5 s more.  What they held must be
        // back before their processes end (a process that ends is given back
        // for anyway).
        std::vector<std::thread> children;
        for (int i = 0; i < 3; ++i)
            children.emplace_back([&] { runChild(exe, "bigquitter", 21, 800); });
        std::this_thread::sleep_for(1300ms); // all three have unsubscribed by now
        done.store(true);
        publishing.join();
        std::this_thread::sleep_for(300ms);

        // The pool, by the name the registry gives the publisher.
        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(21)));
        uint64_t held = ~0ull;
        for (const auto &p : registry.lookup(topicFor(21), comm::discovery::Role::Publisher))
            if (p.id.process.pid == comm::platform::currentPid())
                if (auto pool = comm::transport::ShmDataPool::open(comm::transport::shmPoolName(
                        domainFor(21), comm::detail::fnv1a_64(topicFor(21)), p.id.process, p.id.index)))
                    held = pool->allocatedBytes();
        for (auto &child : children)
            child.join();
        node.stop();
        report(held == 0, held == ~0ull ? std::string("the pool was not found")
                                        : std::to_string(held) + " bytes of the pool still held");
    }

    // ── Scenario 22: two threads publish at once, nothing is reported lost ──
    // Each message is numbered by its publisher; a subscriber that sees a
    // number jump counts the ones between as lost.  The number used to be
    // taken before the send was serialised, so two threads could write 6
    // before 5 into one ring — and the subscriber reported a loss that
    // was none (and cannot be taken back from on_message_lost).
    {
        std::cout << "[22] two threads publish at once: nothing is reported lost ... " << std::flush;
        constexpr int kEach = 50'000;
        comm::Domain domain(domainFor(22));
        comm::Node node("xproc_two_floods", domain);
        auto pub = node.createPublisher<Msg>(topicFor(22), reliable);

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "twofloods", 22, 20000, 2 * kEach); });
        const bool found = waitForSubscribers(*pub, 1, 5000ms);
        std::this_thread::sleep_for(300ms); // the subscriber's side of the ring is open
        auto flood = [&](int32_t first) {
            for (int i = 0; found && i < kEach; ++i)
            {
                Msg m{};
                m.seq = first + i;
                pub->publish(m);
            }
        };
        std::thread a(flood, 0);
        std::thread b(flood, kEach);
        a.join();
        b.join();
        child.join();
        node.stop();
        report(found && rc == 0, !found ? std::string("the subscriber process never showed up")
                                        : "subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 23: the subscribers of one node share the channel ──
    // Five of them, in turn, in the other process: the publisher counts each,
    // and they all announce the one node; the ring is the node's.
    {
        std::cout << "[23] the subscribers of one node share one channel ... " << std::flush;
        comm::Domain domain(domainFor(23));
        comm::Node node("xproc_shared_pub", domain);
        auto pub = node.createPublisher<Msg>(topicFor(23));
        auto registry = expectOk(comm::discovery::ShmRegistry::open(domainFor(23)));

        int rc = -1;
        std::atomic<bool> child_done{false};
        std::thread child([&] { rc = runChild(exe, "sharednode", 23, 3000); child_done.store(true); });

        size_t most = 0;
        bool one_node = false, ring_there = false;
        int32_t seq = 0;
        Stopwatch clock;
        while (!child_done.load())
        {
            Msg m{};
            m.seq = seq++;
            pub->publish(m);
            most = std::max(most, pub->interProcessSubscriberCount());
            if (!one_node && clock.ms() > 1000)
            {
                // Every subscriber over there names the same node, and the
                // ring is named after it.
                const auto subs = registry.lookup(topicFor(23), comm::discovery::Role::Subscriber);
                const uint32_t self = comm::platform::currentPid();
                std::vector<comm::discovery::TopicEndpoint> theirs;
                for (const auto &s : subs)
                    if (s.id.process.pid != self)
                        theirs.push_back(s);
                one_node = theirs.size() == 4 && std::all_of(theirs.begin(), theirs.end(), [&](const auto &s)
                                                             { return s.node == theirs.front().node; });
                if (one_node)
                {
                    for (const auto &p : registry.lookup(topicFor(23), comm::discovery::Role::Publisher))
                    {
                        if (p.id.process.pid != self)
                            continue;
                        const auto name = comm::transport::shmRingName(
                            domainFor(23), comm::detail::fnv1a_64(topicFor(23)), p.id.process, p.id.index,
                            theirs.front().id.process.pid, theirs.front().node,
                            comm::codec::choose(p.encodings, theirs.front().encodings, true).value());
                        auto r = comm::transport::ShmRingReader::open(name);
                        ring_there = r && !r->closed();
                    }
                }
            }
            std::this_thread::sleep_for(kPublishPeriod);
        }
        child.join();
        report(rc == 0 && (most == 4 || most == 5) && one_node && ring_there, // 5: one joined before the one leaving was seen to
               "subscriber process exit code " + std::to_string(rc) + ", most subscribers counted " +
                   std::to_string(most) + (one_node ? "" : ", not all four on one node") +
                   (ring_there ? "" : ", no ring for the node"));
    }

    // ── Scenario 24: subscribers of one node come and go while it receives ──
    {
        std::cout << "[24] subscribers of a receiving node come and go; the node is destroyed ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { runPublisher(24, [&] { return !done.load(); }); });
        std::this_thread::sleep_for(200ms);
        const int rc = runChild(exe, "churn", 24, 3000);
        done.store(true);
        publisher.join();
        report(rc == 0, "subscriber process exit code " + std::to_string(rc));
    }

    // ── Scenario 25: one reading of a message for all of a node's subscribers ──
    // What comes from another process is bytes: read into a message once,
    // on the executor's thread, and that message handed to each of them.
    {
        std::cout << "[25] three subscribers of one node: a large message is decoded once ... " << std::flush;
        comm::Domain domain(domainFor(25));
        comm::Node node("xproc_decode_pub", domain);
        auto pub = node.createPublisher<CountedMsg>(topicFor(25));

        int rc = -1;
        std::atomic<bool> child_done{false};
        std::thread child([&] { rc = runChild(exe, "decodeonce", 25, 2000); child_done.store(true); });
        int32_t seq = 0;
        while (!child_done.load())
        {
            CountedMsg m;
            m.seq = seq++;
            m.note = noteOf(m.seq);
            pub->publish(m);
            std::this_thread::sleep_for(kPublishPeriod);
        }
        child.join();
        // (Nothing is read back here: this process only writes them.)
        report(rc == 0 && g_decoded.load() == 0,
               "subscriber process exit code " + std::to_string(rc) + "; read back in the publisher's process " +
                   std::to_string(g_decoded.load()) + " times");
    }

    std::cout << (failures == 0 ? "\nAll tests passed!\n" : "\nFAILED\n");
    return failures == 0 ? 0 : 1;
}
