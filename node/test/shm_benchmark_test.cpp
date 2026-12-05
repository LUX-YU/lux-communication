/**
 * @file shm_benchmark_test.cpp
 * @brief What the path between two processes of one machine costs: latency of
 *        a single message, sustained throughput of small and of large
 *        messages, and what a subscriber process burns while nothing arrives.
 *
 * The program runs the subscriber and launches itself again as the publisher.
 * Numbers are printed, nothing is asserted: it is a benchmark, run by hand.
 *
 * Throughput is measured with one subscriber, with eight subscribers of one
 * node — they share the channel from the publisher (one ring, one read), so
 * eight should cost the subscriber process little more than one — and with
 * eight subscribers in eight nodes, a ring each (what eight subscribers cost
 * before channels were shared).
 *
 *   shm_benchmark_test             run everything
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <dirent.h>
#include <unistd.h>
#include <fstream>
#include <sstream>
#endif

#include <lux/communication/Node.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/platform/Process.hpp>

namespace comm = lux::communication;
using namespace std::chrono_literals;

namespace
{
    /// Stamped by the publisher with the clock both processes share.
    struct Small
    {
        uint64_t sent_ns;
        uint64_t seq;
        char pad[48];
    };

    constexpr size_t kBigBytes = 1024 * 1024;
    struct Big
    {
        uint64_t sent_ns;
        uint64_t seq;
        char data[kBigBytes - 16];
    };

    constexpr size_t kDomain = 990;

    comm::PublisherOptions reliable()
    {
        comm::PublisherOptions opts;
        opts.qos.reliability = comm::Reliability::Reliable;
        opts.qos.max_blocking_time = 2000ms; // wait for the reader rather than give it up
        opts.shm.ring_slot_count = 64;
        return opts;
    }

    /// CPU time this process has used so far, user and kernel, in milliseconds.
    double processCpuMs()
    {
#ifdef _WIN32
        // GetProcessTimes() charges whoever runs at a clock tick, which a
        // thread that wakes for microseconds hardly ever does.  Cycles are
        // counted exactly; one spinning thread tells how many make a millisecond.
        static const double cycles_per_ms = [] {
            ULONG64 before = 0, after = 0;
            QueryThreadCycleTime(GetCurrentThread(), &before);
            const auto until = std::chrono::steady_clock::now() + 50ms;
            while (std::chrono::steady_clock::now() < until)
            {
            }
            QueryThreadCycleTime(GetCurrentThread(), &after);
            return static_cast<double>(after - before) / 50.0;
        }();
        ULONG64 cycles = 0;
        QueryProcessCycleTime(GetCurrentProcess(), &cycles);
        return static_cast<double>(cycles) / cycles_per_ms;
#else

        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        const auto ms = [](const timeval& t) { return t.tv_sec * 1000.0 + t.tv_usec / 1000.0; };
        return ms(usage.ru_utime) + ms(usage.ru_stime);
#endif
    }

    /// Page faults this process has taken so far (a fresh buffer for a large
    /// message takes one per page it touches).
    uint64_t processPageFaults()
    {
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS c{};
        GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c);
        return c.PageFaultCount;
#else
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        return static_cast<uint64_t>(usage.ru_minflt + usage.ru_majflt);
#endif
    }

#ifndef _WIN32
    /// Linux, with LUX_BENCH_THREADS set: CPU time per thread of this process
    /// (utime + stime in clock ticks), to see which thread spends it.
    std::map<int, long> threadTicks()
    {
        std::map<int, long> out;
        if (!std::getenv("LUX_BENCH_THREADS"))
            return out;
        DIR* dir = opendir("/proc/self/task");
        if (!dir)
            return out;
        while (dirent* e = readdir(dir))
        {
            const int tid = std::atoi(e->d_name);
            if (tid <= 0)
                continue;
            std::ifstream f("/proc/self/task/" + std::string(e->d_name) + "/stat");
            std::string line;
            std::getline(f, line);
            const auto close = line.rfind(')');
            if (close == std::string::npos)
                continue;
            std::istringstream rest(line.substr(close + 2));
            std::string field;
            long utime = 0, stime = 0;
            for (int i = 3; i <= 15 && rest >> field; ++i)
            {
                if (i == 14) utime = std::atol(field.c_str());
                if (i == 15) stime = std::atol(field.c_str());
            }
            out[tid] = utime + stime;
        }
        closedir(dir);
        return out;
    }

    void printThreadTicks(const std::map<int, long>& before, const std::map<int, long>& after, int messages)
    {
        if (after.empty())
            return;
        const double us_per_tick = 1e6 / static_cast<double>(sysconf(_SC_CLK_TCK));
        for (const auto& [tid, ticks] : after)
        {
            const auto it = before.find(tid);
            const long used = ticks - (it == before.end() ? 0 : it->second);
            if (used > 0)
                std::printf("      thread %d%s: %.1f us of CPU per message\n", tid, tid == getpid() ? " (main)" : "",
                            used * us_per_tick / messages);
        }
    }
#else
    std::map<int, long> threadTicks() { return {}; }
    void printThreadTicks(const std::map<int, long>&, const std::map<int, long>&, int) {}
#endif

    // ── Publisher process ───────────────────────────────────────────────────

    /// Give the subscriber process time to find us and open its ring.
    void settle() { std::this_thread::sleep_for(500ms); }

    int publishPaced(const std::string& topic, int count)
    {
        comm::Domain domain(kDomain);
        comm::Node node("bench_pub", domain);
        auto pub = node.createPublisher<Small>(topic);
        settle();
        for (int i = 0; i < count; ++i)
        {
            Small m{};
            m.seq = static_cast<uint64_t>(i);
            m.sent_ns = comm::platform::steadyNowNs();
            pub->publish(m);
            std::this_thread::sleep_for(1ms);
        }
        std::this_thread::sleep_for(200ms);
        return 0;
    }

    int publishFlood(const std::string& topic, int count)
    {
        comm::Domain domain(kDomain);
        comm::Node node("bench_pub", domain);
        auto pub = node.createPublisher<Small>(topic, reliable());
        settle();
        for (int i = 0; i < count; ++i)
        {
            Small m{};
            m.seq = static_cast<uint64_t>(i);
            m.sent_ns = comm::platform::steadyNowNs();
            pub->publish(m);
        }
        std::this_thread::sleep_for(500ms);
        return 0;
    }

    int publishBig(const std::string& topic, int count)
    {
        comm::Domain domain(kDomain);
        comm::Node node("bench_pub", domain);
        auto pub = node.createPublisher<Big>(topic, reliable());
        settle();
        auto msg = std::make_shared<Big>();
        for (int i = 0; i < count; ++i)
        {
            msg->seq = static_cast<uint64_t>(i);
            msg->sent_ns = comm::platform::steadyNowNs();
            pub->publish(*msg);
        }
        std::this_thread::sleep_for(500ms);
        return 0;
    }

    int childMain(const std::string& role, const std::string& topic, int count)
    {
        if (role == "paced")
            return publishPaced(topic, count);
        if (role == "flood")
            return publishFlood(topic, count);
        if (role == "big")
            return publishBig(topic, count);
        return 2;
    }

    int runChild(const std::string& exe, const char* role, const std::string& topic, int count)
    {
        std::string cmd = "\"" + exe + "\" " + role + " " + topic + " " + std::to_string(count);
#ifdef _WIN32
        cmd = "\"" + cmd + "\""; // cmd.exe strips one outer pair of quotes
#endif
        return std::system(cmd.c_str());
    }

    // ── Subscriber process ──────────────────────────────────────────────────

    /// A node with its executor spinning on a thread of its own.
    struct Listener
    {
        comm::Domain domain{kDomain};
        comm::Node node{"bench_sub", domain};
        comm::SingleThreadedExecutor exec;
        std::thread thread;

        void spin()
        {
            exec.addNode(node);
            thread = std::thread([this] { exec.spin(); });
        }
        ~Listener()
        {
            exec.stop();
            if (thread.joinable())
                thread.join();
        }
    };

    void benchLatency(const std::string& exe)
    {
        constexpr int kCount = 2000;
        Listener listener;
        std::vector<uint64_t> latency_ns;
        latency_ns.reserve(kCount);
        auto sub = listener.node.createSubscriber<Small>("bench/latency", [&](const Small& m) {
            latency_ns.push_back(comm::platform::steadyNowNs() - m.sent_ns);
        });
        listener.spin();
        runChild(exe, "paced", "bench/latency", kCount);
        listener.exec.stop();
        listener.thread.join();

        if (latency_ns.empty())
        {
            std::printf("  one message at a time (1 kHz)      nothing arrived\n");
            return;
        }
        std::sort(latency_ns.begin(), latency_ns.end());
        const auto at = [&](double q) {
            return latency_ns[static_cast<size_t>(q * static_cast<double>(latency_ns.size() - 1))] / 1000.0;
        };
        std::printf("  one message at a time (1 kHz)      %zu of %d arrived\n", latency_ns.size(), kCount);
        std::printf("    latency, publish() to callback   min %.0f us   median %.0f us   p99 %.0f us   max %.0f us\n",
                    at(0.0), at(0.5), at(0.99), at(1.0));
    }

    /// @p subscribers, each counting what it gets: all of them in one node,
    /// or with @p node_each each in a node of its own.
    template <typename Msg>
    void benchThroughput(const std::string& exe, const char* role, const std::string& topic,
                         int count, const char* label, double bytes_per_msg, int subscribers = 1,
                         bool node_each = false)
    {
        Listener listener;
        std::vector<std::unique_ptr<comm::Node>> nodes;
        for (int i = 1; node_each && i < subscribers; ++i)
        {
            nodes.push_back(std::make_unique<comm::Node>("bench_sub_" + std::to_string(i), listener.domain));
            listener.exec.addNode(*nodes.back());
        }
        auto nodeOf = [&](int i) -> comm::Node& { return node_each && i > 0 ? *nodes[i - 1] : listener.node; };
        std::atomic<int> got{0}; // by all of them
        std::atomic<uint64_t> first_ns{0}, last_ns{0};
        auto on_message = [&] {
            const uint64_t now = comm::platform::steadyNowNs();
            if (got.fetch_add(1) == 0)
                first_ns.store(now);
            last_ns.store(now);
        };
        std::vector<std::shared_ptr<void>> subs;
        for (int i = 0; i < subscribers; ++i)
        {
            if constexpr (comm::SmallValueMessage<Msg>)
                subs.push_back(nodeOf(i).template createSubscriber<Msg>(topic, [&](const Msg&) { on_message(); }));
            else
                subs.push_back(nodeOf(i).template createSubscriber<Msg>(topic, [&](std::shared_ptr<Msg>) { on_message(); }));
        }
        listener.spin();
        processCpuMs(); // calibrates on first use
        const double cpu_before = processCpuMs();
        const uint64_t faults_before = processPageFaults();
        const auto ticks_before = threadTicks();
        runChild(exe, role, topic, count);
        const double cpu_ms = processCpuMs() - cpu_before;
        const uint64_t faults = processPageFaults() - faults_before;
        const auto ticks_after = threadTicks();

        const int n = got.load() / subscribers; // each
        if (n < 2)
        {
            std::printf("  %-34s nothing arrived\n", label);
            return;
        }
        const double seconds = static_cast<double>(last_ns.load() - first_ns.load()) / 1e9;
        const double rate = (n - 1) / seconds;
        std::printf("  %-34s x%d%s: %d of %d arrived (each)   %.0f msg/s   %.1f MB/s   %.2f us of CPU, %.1f page faults per message\n",
                    label, subscribers, node_each ? " in as many nodes" : "", n, count, rate,
                    rate * bytes_per_msg / (1024.0 * 1024.0), 1000.0 * cpu_ms / n, static_cast<double>(faults) / n);
        printThreadTicks(ticks_before, ticks_after, n);
        subs.clear();
        for (auto& node : nodes)
            node->stop();
    }

    void benchIdle()
    {
        // A subscriber with a publisher process would be the honest setup, but
        // what the IO thread does while nothing arrives does not depend on it:
        // one connected ring or none, it is waiting for the same thing.
        Listener listener;
        auto sub = listener.node.createSubscriber<Small>("bench/idle", [](const Small&) {});
        listener.spin();
        std::this_thread::sleep_for(200ms);
        processCpuMs(); // calibrates on first use

        const double before = processCpuMs();
        const auto start = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(3000ms);
        const double used = processCpuMs() - before;
        const double wall =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::printf("  idle subscriber process            %.2f ms of CPU in %.0f ms (%.3f%% of one core)\n",
                    used, wall, 100.0 * used / wall);
    }
}

int main(int argc, char** argv)
{
    if (argc == 4)
        return childMain(argv[1], argv[2], std::atoi(argv[3]));

    // `shm_benchmark_test <case>`: only one of them, for a profiler.  Cases:
    // latency, small1, big1, small8, big8, smallnodes, bignodes, idle.
    const std::string exe = argv[0];
    const std::string only = argc == 2 ? argv[1] : "";
    const auto want = [&](const char* name) { return only.empty() || only == name; };
    std::printf("Between two processes of one machine (shared memory)\n");
    if (want("latency"))
        benchLatency(exe);
    for (const auto& [subscribers, node_each, suffix] :
         {std::tuple{1, false, "1"}, std::tuple{8, false, "8"}, std::tuple{8, true, "nodes"}})
    {
        if (want((std::string("small") + suffix).c_str()))
            benchThroughput<Small>(exe, "flood", "bench/small", 500000, "64-byte messages, as fast as they go",
                                   sizeof(Small), subscribers, node_each);
        if (want((std::string("big") + suffix).c_str()))
            benchThroughput<Big>(exe, "big", "bench/big", 1000, "1 MB messages, as fast as they go", sizeof(Big),
                                 subscribers, node_each);
    }
    if (want("idle"))
        benchIdle();
    return 0;
}
