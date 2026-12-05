/**
 * @file serialization_bench.cpp
 * @brief What each way of carrying a built-in message costs: as the struct
 *        it is, as protobuf, as flatbuffers.  Not a test: it prints numbers.
 *
 *   serialization_bench codec
 *       Per message and encoding, in one process: the bytes on the wire, the
 *       time to write a message and to read one — into a new object, as a
 *       subscriber does, and into one that is there already, which leaves
 *       out what getting the memory costs — and (where the platform lets a
 *       program count them) the heap allocations of writing and reading.
 *
 *   serialization_bench memory <encoding> <width> <height> <encode|decode|both> [frames]
 *       The memory of a process that writes and/or reads that many frames
 *       of a stamped image: its peak, and what it still holds afterwards.
 *
 *   serialization_bench pub <encoding> <shm|net|loopback> <width> <height> <hz> <seconds> [reliable]
 *   serialization_bench sub <encoding> <shm|net|loopback> <seconds>
 *       A stream of stamped images from one process to another through the
 *       node API; the subscriber prints what arrived, how fast and how late.
 *       `net` is for two machines (or two containers); `loopback` makes two
 *       processes of one machine use sockets.  hz 0 = as fast as it goes.
 *
 * <encoding> is native, protobuf or flatbuffers.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <lux/communication/Node.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/detail/Codecs.hpp>

#ifdef LUX_HAVE_CODEC_PROTOBUF
#include <lux/communication/codec/protobuf.hpp>
#endif
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
#include <lux/communication/codec/flatbuffers.hpp>
#endif

#include "samples.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <Psapi.h>
#else
#include <time.h>
#endif

namespace comm = lux::communication;
namespace codec = lux::communication::codec;
using namespace test_samples;
using Clock = std::chrono::steady_clock;

// ── Counting heap allocations ───────────────────────────────────────────────
//
// On Linux a program's operator new replaces the one every shared library it
// loads uses, so what protobuf and flatbuffers allocate is counted here.  On
// Windows each DLL has its own; there the counts are not shown.

#ifndef _WIN32
namespace
{
    std::atomic<uint64_t> g_allocations{0};
    std::atomic<uint64_t> g_allocated_bytes{0};
}

void* operator new(std::size_t size)
{
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    g_allocated_bytes.fetch_add(size, std::memory_order_relaxed);
    if (void* p = std::malloc(size ? size : 1))
        return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#endif

namespace
{
    struct AllocationCount
    {
        uint64_t count = 0, bytes = 0;
    };
    AllocationCount allocationsNow()
    {
#ifndef _WIN32
        return {g_allocations.load(), g_allocated_bytes.load()};
#else
        return {};
#endif
    }
    constexpr bool kCountsAllocations =
#ifndef _WIN32
        true;
#else
        false;
#endif

    // ── The process's memory and CPU time ──

    struct Memory
    {
        double now_mb = 0, peak_mb = 0;
    };
    Memory memoryNow()
    {
        Memory m;
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS counters{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        {
            m.now_mb = static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
            m.peak_mb = static_cast<double>(counters.PeakWorkingSetSize) / (1024.0 * 1024.0);
        }
#else
        if (FILE* f = std::fopen("/proc/self/status", "r"))
        {
            char line[256];
            while (std::fgets(line, sizeof(line), f))
            {
                long kb = 0;
                if (std::sscanf(line, "VmRSS: %ld kB", &kb) == 1)
                    m.now_mb = static_cast<double>(kb) / 1024.0;
                else if (std::sscanf(line, "VmHWM: %ld kB", &kb) == 1)
                    m.peak_mb = static_cast<double>(kb) / 1024.0;
            }
            std::fclose(f);
        }
#endif
        return m;
    }

    /// CPU time this process has used, all threads, in seconds.
    double cpuSeconds()
    {
#ifdef _WIN32
        FILETIME created, exited, kernel, user;
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
            return 0;
        auto ticks = [](const FILETIME& t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
        return static_cast<double>(ticks(kernel) + ticks(user)) * 100e-9;
#else
        timespec t{};
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
        return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
#endif
    }

    uint64_t nowNs()
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
    }

    // ── Formats ──

    // The formats, by names that are there whether the build has them or not.
#ifdef LUX_HAVE_CODEC_PROTOBUF
    constexpr codec::Format kProtobuf = codec::kProtobuf;
#else
    constexpr codec::Format kProtobuf = codec::Format::None;
#endif
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
    constexpr codec::Format kFlatbuffers = codec::kFlatbuffers;
#else
    constexpr codec::Format kFlatbuffers = codec::Format::None;
#endif

    bool bindFormat(const std::string& encoding)
    {
        if (encoding == "native")
            return true;
        if (encoding == "protobuf")
        {
#ifdef LUX_HAVE_CODEC_PROTOBUF
            codec::registerProtobuf();
            return true;
#endif
        }
        if (encoding == "flatbuffers")
        {
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
            codec::registerFlatbuffers();
            return true;
#endif
        }
        std::fprintf(stderr, "encoding '%s' is not in this build\n", encoding.c_str());
        return false;
    }

    std::vector<codec::Format> formatsOf(const std::string& encoding)
    {
        if (encoding == "protobuf")
            return {kProtobuf};
        if (encoding == "flatbuffers")
            return {kFlatbuffers};
        // A stamped image is written field by field: that is its own encoding.
        return {codec::Format::Custom};
    }

    /// The codec of @p T for @p encoding, of those this process has.
    template <typename T>
    codec::Codec codecOf(const std::string& encoding)
    {
        auto wanted = formatsOf(encoding);
        if (encoding == "native")
            wanted.push_back(codec::Format::Native);
        for (const codec::Codec& c : comm::detail::codecsOf<T>())
            if (std::find(wanted.begin(), wanted.end(), c.id.format()) != wanted.end())
                return c;
        std::fprintf(stderr, "no %s codec\n", encoding.c_str());
        std::exit(2);
    }

    /// An image of noise: pixels that no encoding can make smaller.
    sm::ImageS noise(int width, int height, int channels = 3)
    {
        sm::ImageS image(width, height, channels);
        std::mt19937_64 rng(static_cast<uint64_t>(width) * 7919u + static_cast<uint64_t>(height));
        auto* bytes = static_cast<unsigned char*>(image.data());
        const size_t n = image.sizeBytes();
        for (size_t i = 0; i < n; ++i)
            bytes[i] = static_cast<unsigned char>(rng());
        return image;
    }

    // ════════════════════════════════════════════════════════════════════════
    //  codec: one process, every message and encoding
    // ════════════════════════════════════════════════════════════════════════

    struct Timing
    {
        double ns = 0;           ///< per message, the best of the batches
        double allocations = 0;  ///< per message
        double allocated_kb = 0; ///< per message
    };

    /// Run @p once in batches for about @p seconds; the fastest batch counts
    /// (what the code costs, without whatever else the machine was doing).
    template <typename Fn>
    Timing measure(Fn&& once, double seconds = 0.4)
    {
        // How many fit a batch of about 20 ms.
        size_t per_batch = 1;
        for (;;)
        {
            const auto t0 = Clock::now();
            for (size_t i = 0; i < per_batch; ++i)
                once();
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            if (ms >= 20.0 || per_batch >= (size_t{1} << 24))
                break;
            per_batch *= 2;
        }

        Timing best;
        best.ns = 1e300;
        const auto until = Clock::now() + std::chrono::duration<double>(seconds);
        do
        {
            const AllocationCount a0 = allocationsNow();
            const auto t0 = Clock::now();
            for (size_t i = 0; i < per_batch; ++i)
                once();
            const double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / static_cast<double>(per_batch);
            const AllocationCount a1 = allocationsNow();
            if (ns < best.ns)
            {
                best.ns = ns;
                best.allocations = static_cast<double>(a1.count - a0.count) / static_cast<double>(per_batch);
                best.allocated_kb = static_cast<double>(a1.bytes - a0.bytes) / static_cast<double>(per_batch) / 1024.0;
            }
        } while (Clock::now() < until);
        return best;
    }

    std::string timeText(double ns)
    {
        char text[32];
        if (ns < 1e3)
            std::snprintf(text, sizeof(text), "%.0f ns", ns);
        else if (ns < 1e6)
            std::snprintf(text, sizeof(text), "%.2f us", ns / 1e3);
        else
            std::snprintf(text, sizeof(text), "%.2f ms", ns / 1e6);
        return text;
    }

    template <typename T>
    void benchMessage(const char* name, const T& sample)
    {
        for (const codec::Codec& c : comm::detail::codecsOf<T>())
        {
            const size_t size = c.measure(&sample);
            std::vector<char> wire(size);
            c.write(&sample, wire.data(), size);

            // Writing: measured and written into a buffer that is there
            // already, as the transport's is.
            const Timing write = measure([&]
            {
                const size_t n = c.measure(&sample);
                c.write(&sample, wire.data(), n);
            });

            // Reading: into a new object each time, as a subscriber does —
            // for an image that includes getting the memory for its pixels.
            bool ok = true;
            const Timing read = measure([&]
            {
                auto msg = std::make_shared<T>();
                ok = c.read(msg.get(), wire.data(), wire.size()) && ok;
            });

            // And into the same object every time: what the decoding itself
            // costs, the memory being there.
            T back{};
            const Timing reread = measure([&] { ok = c.read(&back, wire.data(), wire.size()) && ok; });
            const bool intact = same(sample, back);

            char allocations[64] = "";
            if (kCountsAllocations)
                std::snprintf(allocations, sizeof(allocations), " | %5.1f / %8.1f KiB | %5.1f / %8.1f KiB",
                              write.allocations, write.allocated_kb, read.allocations, read.allocated_kb);
            std::printf("| %-26s | %-11s | %9zu | %10s | %10s | %10s%s |%s\n", name,
                        codec::formatName(c.id.format()).c_str(), size, timeText(write.ns).c_str(),
                        timeText(read.ns).c_str(), timeText(reread.ns).c_str(), allocations,
                        ok && intact ? "" : "  <-- DOES NOT READ BACK");
        }
    }

    int runCodec()
    {
        bindFormat("flatbuffers");
        bindFormat("protobuf");

        std::printf("| %-26s | %-11s | %9s | %10s | %10s | %10s%s |\n", "message", "encoding", "bytes", "write",
                    "read (new)", "read (same)",
                    kCountsAllocations ? " | write: allocations     | read (new): allocations" : "");
        std::printf("|%s|%s|%s|%s|%s|%s%s|\n", std::string(28, '-').c_str(), std::string(13, '-').c_str(),
                    std::string(11, '-').c_str(), std::string(12, '-').c_str(), std::string(12, '-').c_str(),
                    std::string(12, '-').c_str(),
                    kCountsAllocations ? "|------------------------|------------------------" : "");

        benchMessage<gm::PoseStampedS>("PoseStamped", {sampleTimestamp(), samplePose()});
        benchMessage<sm::ImuStampedS>("ImuStamped", {sampleTimestamp(), sampleImu()});
        benchMessage<sm::NavsatStampedS>("NavsatStamped", {sampleTimestamp(), sampleNavsat()});
        benchMessage<sm::ImageStampedS>("Image 640x480x3", {sampleTimestamp(), noise(640, 480)});
        benchMessage<sm::ImageStampedS>("Image 1920x1080x3", {sampleTimestamp(), noise(1920, 1080)});
        {
            sm::ImageGroupStampedS stereo;
            stereo.timestamp = sampleTimestamp();
            stereo.images.push_back(noise(1280, 720));
            stereo.images.push_back(noise(1280, 720));
            benchMessage("ImageGroup 2x1280x720x3", stereo);
        }
        return 0;
    }

    // ════════════════════════════════════════════════════════════════════════
    //  memory: one process, one encoding
    // ════════════════════════════════════════════════════════════════════════

    int runMemory(const std::string& encoding, int width, int height, const std::string& role, int frames)
    {
        if (!bindFormat(encoding))
            return 2;
        const codec::Codec c = codecOf<sm::ImageStampedS>(encoding);
        const bool encodes = role != "decode";
        const bool decodes = role != "encode";

        // Before the loop there is what the loop itself needs whatever the
        // encoding: the frame, and the transport's buffer with it on the wire.
        const sm::ImageStampedS frame{sampleTimestamp(), noise(width, height)};
        const size_t size = c.measure(&frame);
        std::vector<char> wire(size);
        c.write(&frame, wire.data(), size);
        const double frame_mb = static_cast<double>(frame.image.sizeBytes()) / (1024.0 * 1024.0);

        // The decoded frame is there in every encoding too: one is held
        // while the loop runs, as a subscriber's queue holds what it got.
        std::shared_ptr<sm::ImageStampedS> held;
        if (decodes)
        {
            held = std::make_shared<sm::ImageStampedS>();
            c.read(held.get(), wire.data(), wire.size());
        }
        const Memory before = memoryNow();

        std::thread worker([&]
        {
            for (int i = 0; i < frames; ++i)
            {
                if (encodes)
                {
                    const size_t n = c.measure(&frame);
                    c.write(&frame, wire.data(), n);
                }
                if (decodes)
                {
                    auto msg = std::make_shared<sm::ImageStampedS>();
                    c.read(msg.get(), wire.data(), wire.size());
                    held = std::move(msg);
                }
            }
            // Still on the thread that did the work: what it keeps for the
            // next message is still there.
            const Memory after = memoryNow();
            std::printf("MEMORY %-11s %dx%d %-6s frame %.2f MiB, wire %zu bytes: before %.1f MiB, "
                        "held afterwards +%.1f MiB (%.2f frames), peak +%.1f MiB (%.2f frames)\n",
                        encoding.c_str(), width, height, role.c_str(), frame_mb, size, before.now_mb,
                        after.now_mb - before.now_mb, (after.now_mb - before.now_mb) / frame_mb,
                        after.peak_mb - before.now_mb, (after.peak_mb - before.now_mb) / frame_mb);
        });
        worker.join();
        return 0;
    }

    // ════════════════════════════════════════════════════════════════════════
    //  pub / sub: two processes, through the node API
    // ════════════════════════════════════════════════════════════════════════

    constexpr size_t kDomain = 5600;
    const char* kTopic = "bench/image";

    comm::NodeOptions nodeOptions(const std::string& path)
    {
        comm::NodeOptions opts;
        opts.reach = path == "shm" ? comm::Reach::Machine : comm::Reach::Network;
        if (path == "loopback")
            opts.network = comm::NodeOptions::Network::loopbackForTesting();
        return opts;
    }

    int runPublisher(const std::string& encoding, const std::string& path, int width, int height, double hz,
                     double seconds, bool reliable)
    {
        if (!bindFormat(encoding))
            return 2;
        comm::Domain domain(kDomain);
        comm::Node node("bench_pub", domain, nodeOptions(path));
        comm::PublisherOptions opts;
        opts.encodings = formatsOf(encoding);
        opts.shm.pool_size = 512ull * 1024 * 1024;
        if (reliable)
            opts.qos.reliability = comm::Reliability::Reliable;
        auto pub = node.createPublisher<sm::ImageStampedS>(kTopic, opts);

        sm::ImageStampedS frame{sampleTimestamp(), noise(width, height)};

        // Nothing is measured before somebody listens.
        const auto wait_until = Clock::now() + std::chrono::seconds(15);
        while (pub->interProcessSubscriberCount() == 0 && Clock::now() < wait_until)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (pub->interProcessSubscriberCount() == 0)
        {
            std::printf("PUB %s %s: no subscriber\n", encoding.c_str(), path.c_str());
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300)); // its connection settles

        const double cpu0 = cpuSeconds();
        const auto t0 = Clock::now();
        const auto until = t0 + std::chrono::duration<double>(seconds);
        uint64_t sent = 0;
        while (Clock::now() < until)
        {
            frame.timestamp.secs = ++sent;
            frame.timestamp.nsecs = nowNs();
            pub->publish(frame);
            if (hz > 0)
                std::this_thread::sleep_until(t0 + std::chrono::duration<double>(static_cast<double>(sent) / hz));
        }
        const double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();
        const double cpu = cpuSeconds() - cpu0;

        // The last message of the stream: the subscriber stops on it.
        frame.timestamp.secs = 0;
        for (int i = 0; i < 20; ++i)
        {
            pub->publish(frame);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        const Memory memory = memoryNow();
        std::printf("PUB %-11s %-8s %dx%d: %llu sent in %.2f s (%.1f /s), CPU %.2f ms per message, peak memory %.0f MiB\n",
                    encoding.c_str(), path.c_str(), width, height, static_cast<unsigned long long>(sent), elapsed,
                    static_cast<double>(sent) / elapsed, cpu * 1e3 / static_cast<double>(sent), memory.peak_mb);
        return 0;
    }

    int runSubscriber(const std::string& encoding, const std::string& path, double seconds)
    {
        if (!bindFormat(encoding))
            return 2;
        comm::Domain domain(kDomain);
        comm::Node node("bench_sub", domain, nodeOptions(path));
        comm::SubscriberOptions opts;
        opts.encodings = formatsOf(encoding);

        std::vector<double> latency_ms;
        latency_ms.reserve(1 << 16);
        uint64_t received = 0, bytes = 0, highest = 0;
        Clock::time_point first{}, last{};
        double cpu_first = 0, cpu_last = 0;
        std::atomic<bool> done{false};

        auto sub = node.createSubscriber<sm::ImageStampedS>(
            kTopic,
            [&](std::shared_ptr<sm::ImageStampedS> m)
            {
                if (m->timestamp.secs == 0)
                {
                    done.store(true);
                    return;
                }
                const auto now = Clock::now();
                if (received == 0)
                {
                    first = now;
                    cpu_first = cpuSeconds();
                }
                last = now;
                cpu_last = cpuSeconds();
                ++received;
                bytes += m->image.sizeBytes();
                highest = std::max<uint64_t>(highest, m->timestamp.secs);
                // Comparable when both processes run on one machine.
                latency_ms.push_back(static_cast<double>(static_cast<int64_t>(nowNs() - m->timestamp.nsecs)) * 1e-6);
            },
            opts);

        comm::SingleThreadedExecutor exec;
        exec.addNode(node);
        std::thread spin([&] { exec.spin(); });
        const auto until = Clock::now() + std::chrono::duration<double>(seconds);
        while (!done.load() && Clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        exec.stop();
        spin.join();

        if (received < 2)
        {
            std::printf("SUB %s %s: %llu received\n", encoding.c_str(), path.c_str(), static_cast<unsigned long long>(received));
            return 1;
        }
        std::sort(latency_ms.begin(), latency_ms.end());
        auto at = [&](double q) { return latency_ms[static_cast<size_t>(q * static_cast<double>(latency_ms.size() - 1))]; };
        double sum = 0;
        for (const double v : latency_ms)
            sum += v;
        const double elapsed = std::chrono::duration<double>(last - first).count();
        const Memory memory = memoryNow();
        std::printf("SUB %-11s %-8s: %llu of %llu received (%.1f%% lost), %.1f /s, %.1f MiB/s, "
                    "latency ms mean %.2f p50 %.2f p99 %.2f max %.2f, CPU %.2f ms per message, peak memory %.0f MiB\n",
                    encoding.c_str(), path.c_str(), static_cast<unsigned long long>(received),
                    static_cast<unsigned long long>(highest),
                    100.0 * static_cast<double>(highest - received) / static_cast<double>(highest),
                    static_cast<double>(received - 1) / elapsed,
                    static_cast<double>(bytes) / (1024.0 * 1024.0) / elapsed, sum / static_cast<double>(latency_ms.size()),
                    at(0.5), at(0.99), latency_ms.back(), (cpu_last - cpu_first) * 1e3 / static_cast<double>(received - 1),
                    memory.peak_mb);
        return 0;
    }

    int usage()
    {
        std::fprintf(stderr,
                     "serialization_bench codec\n"
                     "serialization_bench memory <encoding> <width> <height> <encode|decode|both> [frames]\n"
                     "serialization_bench pub <encoding> <shm|net|loopback> <width> <height> <hz> <seconds> [reliable]\n"
                     "serialization_bench sub <encoding> <shm|net|loopback> <seconds>\n"
                     "  <encoding>: native, protobuf, flatbuffers\n");
        return 2;
    }
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 1 << 12);
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "codec")
        return runCodec();
    if (mode == "memory" && argc >= 6)
        return runMemory(argv[2], std::atoi(argv[3]), std::atoi(argv[4]), argv[5], argc > 6 ? std::atoi(argv[6]) : 200);
    if (mode == "pub" && argc >= 8)
        return runPublisher(argv[2], argv[3], std::atoi(argv[4]), std::atoi(argv[5]), std::atof(argv[6]),
                            std::atof(argv[7]), argc > 8 && std::string(argv[8]) == "reliable");
    if (mode == "sub" && argc >= 5)
        return runSubscriber(argv[2], argv[3], std::atof(argv[4]));
    return usage();
}
