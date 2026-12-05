/**
 * @file encoding_test.cpp
 * @brief Which encoding a publisher and a subscriber in different processes
 *        end up using, and that they do not connect when they share none.
 *
 * The encodings here belong to two toy formats, given to the process the way
 * a real one is (codec/Registry.hpp): each writes a tag in front of the
 * message and, on reading, notes that tag in the message — so a subscriber
 * can tell by which way a message came.
 *
 * The other process is this executable again, as the publisher.  Scenarios
 * over shared memory use two processes as they are; the ones over the network
 * use the library's loopback switch, as net_path_test does.
 *
 *   1  shared memory: the subscriber accepts one of the publisher's two encodings
 *   2  nothing in common: not connected, nothing arrives
 *   3  one publisher, two subscribers that accept different encodings
 *   4  network, datagrams: the publisher's order decides
 *   5  network, TCP: each connection gets the encoding it asked for
 *   6  the same struct laid out differently in the two processes falls back to a bound encoding
 *   7  a struct's own bytes are preferred on one machine, a bound encoding between machines
 *   8  loaned messages reach subscribers of both kinds
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <lux/communication/Node.hpp>
#include <lux/communication/codec/Registry.hpp>
#include <lux/communication/discovery/DiscoveryService.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>

namespace comm = lux::communication;
namespace codec = lux::communication::codec;
using namespace std::chrono_literals;
using std::chrono::milliseconds;

namespace
{
    // The two toy formats.
    constexpr codec::Format kA = static_cast<codec::Format>(static_cast<uint8_t>(codec::Format::User) + 1);
    constexpr codec::Format kB = static_cast<codec::Format>(static_cast<uint8_t>(codec::Format::User) + 2);

    /// A message nothing brings across by itself: it has a string in it.
    struct Reading
    {
        int32_t seq = 0;
        char via = '-'; ///< set on arrival: the tag of the encoding it came in
        std::string label;
    };

    /// A plain struct: its own bytes are an encoding.
    struct Pod
    {
        int32_t seq;
        char via; ///< 'N' as published; a bound encoding overwrites it on arrival
    };

    /// What another build of the program might have made of Pod: one more
    /// field, another size.  Used by the publisher process of scenario 6
    /// under the same message name.
    struct PodGrown
    {
        int32_t seq;
        char via;
        int32_t added;
    };
}

LUX_COMMUNICATION_MESSAGE_NAME(Reading, "test.encoding.Reading");
LUX_COMMUNICATION_MESSAGE_NAME(Pod, "test.encoding.Pod");
LUX_COMMUNICATION_MESSAGE_NAME(PodGrown, "test.encoding.Pod");

namespace
{
    // ── The toy encodings ───────────────────────────────────────────────────

    /// Reading as: tag, seq, then the label's bytes.
    template <char Tag>
    struct ReadingAs
    {
        static size_t measure(const Reading& m) { return 1 + sizeof(m.seq) + m.label.size(); }

        static bool write(const Reading& m, void* dst, size_t size)
        {
            if (size != measure(m))
                return false;
            auto* out = static_cast<char*>(dst);
            out[0] = Tag;
            std::memcpy(out + 1, &m.seq, sizeof(m.seq));
            std::memcpy(out + 1 + sizeof(m.seq), m.label.data(), m.label.size());
            return true;
        }

        static bool read(Reading& m, const void* bytes, size_t size)
        {
            const auto* in = static_cast<const char*>(bytes);
            if (size < 1 + sizeof(m.seq) || in[0] != Tag)
                return false;
            std::memcpy(&m.seq, in + 1, sizeof(m.seq));
            m.label.assign(in + 1 + sizeof(m.seq), size - 1 - sizeof(m.seq));
            m.via = Tag;
            return true;
        }

        static codec::Codec make(codec::Format format)
        {
            return codec::Codec{codec::EncodingId(format, 0),
                                &codec::Typed<Reading>::measure<&measure>,
                                &codec::Typed<Reading>::write<&write>,
                                &codec::Typed<Reading>::read<&read>};
        }
    };

    /// Either Pod as: 'B', then seq.  The layout does not come into it.
    template <typename P>
    struct PodAsB
    {
        static size_t measure(const P&) { return 1 + sizeof(int32_t); }

        static bool write(const P& m, void* dst, size_t size)
        {
            if (size != 1 + sizeof(int32_t))
                return false;
            auto* out = static_cast<char*>(dst);
            out[0] = 'B';
            std::memcpy(out + 1, &m.seq, sizeof(int32_t));
            return true;
        }

        static bool read(P& m, const void* bytes, size_t size)
        {
            const auto* in = static_cast<const char*>(bytes);
            if (size != 1 + sizeof(int32_t) || in[0] != 'B')
                return false;
            std::memcpy(&m.seq, in + 1, sizeof(int32_t));
            m.via = 'B';
            return true;
        }

        static codec::Codec make()
        {
            return codec::Codec{codec::EncodingId(kB, 0),
                                &codec::Typed<P>::template measure<&measure>,
                                &codec::Typed<P>::template write<&write>,
                                &codec::Typed<P>::template read<&read>};
        }
    };

    /// Registers the formats named, in that order — the order of preference —
    /// and gives Reading its codec of each.  "ab", "ba", "a", "b".
    void bindReading(const std::string& which)
    {
        for (const char c : which)
        {
            if (c == 'a')
            {
                codec::registerFormat(kA, "toy-a");
                codec::bind<Reading>("test.encoding.Reading", ReadingAs<'A'>::make(kA));
            }
            else if (c == 'b')
            {
                codec::registerFormat(kB, "toy-b");
                codec::bind<Reading>("test.encoding.Reading", ReadingAs<'B'>::make(kB));
            }
        }
    }

    // ── Scenarios ───────────────────────────────────────────────────────────

    constexpr auto kPeriod = 5ms;
    /// Larger than PublisherOptions::network.large_message_threshold: travels by TCP.
    constexpr size_t kBigLabel = 100 * 1024;

    bool overNetwork(int scenario) { return scenario == 4 || scenario == 5 || scenario == 17; }

    std::string topicFor(int scenario) { return "encoding/" + std::to_string(scenario); }
    size_t domainFor(int scenario) { return 5300 + static_cast<size_t>(scenario); }

    comm::NodeOptions nodeOptions(int scenario)
    {
        comm::NodeOptions opts;
        opts.reach = overNetwork(scenario) ? comm::Reach::Network : comm::Reach::Machine;
        if (overNetwork(scenario))
            opts.network = comm::NodeOptions::Network::loopbackForTesting(); // the network path between two processes of this machine
        return opts;
    }

    /// What a subscriber saw.  Filled on the executor thread, read once that
    /// thread has stopped.
    struct Stream
    {
        std::vector<int32_t> seqs;
        std::string vias; ///< one character per message
        int corrupt = 0;

        void note(int32_t seq, char via)
        {
            seqs.push_back(seq);
            vias.push_back(via);
        }
        int disorder() const
        {
            int n = 0;
            for (size_t i = 1; i < seqs.size(); ++i)
                if (seqs[i] <= seqs[i - 1])
                    ++n;
            return n;
        }
        bool allVia(char tag) const { return vias.find_first_not_of(tag) == std::string::npos; }
        std::string summary() const
        {
            std::string kinds;
            for (const char c : vias)
                if (kinds.find(c) == std::string::npos)
                    kinds.push_back(c);
            return std::to_string(seqs.size()) + " received via '" + kinds + "'";
        }
    };

    /// A node with its executor spinning on a thread of its own.
    struct Listener
    {
        explicit Listener(int scenario) : domain(domainFor(scenario)), node("enc_sub", domain, nodeOptions(scenario)) {}

        comm::Domain domain;
        comm::Node node;
        comm::SingleThreadedExecutor exec;
        std::thread thread;

        void spin()
        {
            exec.addNode(node);
            thread = std::thread([this] { exec.spin(); });
        }
        void finish()
        {
            exec.stop();
            if (thread.joinable())
                thread.join();
        }
        ~Listener() { finish(); }
    };

    comm::SubscriberOptions accepting(std::vector<codec::Format> formats)
    {
        comm::SubscriberOptions opts;
        opts.encodings = std::move(formats);
        return opts;
    }

    // ── The publisher process ───────────────────────────────────────────────

    /// Exit codes: 0, or 20 + the number of subscribers the publisher still
    /// had when @p expect_none says it should have found none.
    template <typename KeepGoing>
    int publishReadings(int scenario, size_t label_size, bool expect_none, KeepGoing&& keep_going)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("enc_pub", domain, nodeOptions(scenario));
        auto pub = node.createPublisher<Reading>(topicFor(scenario));
        Reading msg;
        msg.label.assign(label_size, 'x');
        size_t most_subscribers = 0;
        while (keep_going())
        {
            ++msg.seq;
            msg.via = '-';
            pub->publish(msg);
            most_subscribers = std::max(most_subscribers, pub->interProcessSubscriberCount());
            std::this_thread::sleep_for(label_size >= kBigLabel ? kPeriod * 4 : kPeriod);
        }
        return expect_none && most_subscribers != 0 ? 20 + static_cast<int>(most_subscribers) : 0;
    }

    template <typename P, typename KeepGoing>
    void publishPods(int scenario, bool loaned, KeepGoing&& keep_going)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("enc_pub", domain, nodeOptions(scenario));
        auto pub = node.createPublisher<P>(topicFor(scenario));
        int32_t seq = 0;
        while (keep_going())
        {
            ++seq;
            if (loaned)
            {
                auto loan = pub->loan();
                loan->seq = seq;
                loan->via = 'N';
                pub->publish(std::move(loan));
            }
            else
            {
                P msg{};
                msg.seq = seq;
                msg.via = 'N';
                pub->publish(msg);
            }
            std::this_thread::sleep_for(kPeriod);
        }
    }

    int childMain(const std::string& role, int scenario, int ms)
    {
        const auto until = std::chrono::steady_clock::now() + milliseconds{ms};
        auto time_left = [&] { return std::chrono::steady_clock::now() < until; };

        // "reading:<which>": Reading, with those formats registered in that order.
        if (role.rfind("reading:", 0) == 0)
        {
            bindReading(role.substr(8));
            return publishReadings(scenario, 16, /*expect_none=*/scenario == 2, time_left);
        }
        if (role.rfind("big:", 0) == 0)
        {
            bindReading(role.substr(4));
            return publishReadings(scenario, kBigLabel, false, time_left);
        }
        if (role == "grown") // another layout of Pod, with the bound encoding
        {
            codec::bind<PodGrown>("test.encoding.Pod", PodAsB<PodGrown>::make());
            publishPods<PodGrown>(scenario, false, time_left);
            return 0;
        }
        if (role == "grown-bare") // another layout of Pod and nothing else
        {
            publishPods<PodGrown>(scenario, false, time_left);
            return 0;
        }
        if (role == "pod" || role == "pod-loan")
        {
            codec::bind<Pod>("test.encoding.Pod", PodAsB<Pod>::make());
            publishPods<Pod>(scenario, role == "pod-loan", time_left);
            return 0;
        }
        return 2;
    }

    // ── Process plumbing ────────────────────────────────────────────────────

    int runChild(const std::string& exe, const std::string& role, int scenario, int ms)
    {
        std::string cmd = "\"" + exe + "\" " + role + " " + std::to_string(scenario) + " " + std::to_string(ms);
#ifdef _WIN32
        cmd = "\"" + cmd + "\""; // cmd.exe strips one outer pair of quotes
#endif
        return std::system(cmd.c_str());
    }

    int failures = 0;

    void report(bool ok, const std::string& detail)
    {
        std::cout << (ok ? "OK" : "FAILED") << "  (" << detail << ")\n";
        if (!ok)
            ++failures;
    }

    /// Listen to Reading on @p scenario with one subscriber per entry of
    /// @p accepted while the publisher process @p role runs.
    std::vector<Stream> listenReadings(const std::string& exe, const std::string& role, int scenario,
                                       std::vector<std::vector<codec::Format>> accepted, int* child_rc = nullptr)
    {
        std::vector<Stream> streams(accepted.size());
        Listener listener(scenario);
        std::vector<std::shared_ptr<void>> subs;
        for (size_t i = 0; i < accepted.size(); ++i)
        {
            subs.push_back(listener.node.createSubscriber<Reading>(
                topicFor(scenario),
                [&streams, i](std::shared_ptr<Reading> m)
                {
                    streams[i].note(m->seq, m->via);
                    if (m->label.find_first_not_of('x') != std::string::npos)
                        ++streams[i].corrupt;
                },
                accepting(accepted[i])));
        }
        listener.spin();
        const int rc = runChild(exe, role, scenario, 1800);
        if (child_rc)
            *child_rc = rc;
        std::this_thread::sleep_for(100ms);
        listener.finish();
        return streams;
    }

    std::vector<Stream> listenPods(const std::string& exe, const std::string& role, int scenario,
                                   std::vector<std::vector<codec::Format>> accepted)
    {
        std::vector<Stream> streams(accepted.size());
        Listener listener(scenario);
        std::vector<std::shared_ptr<void>> subs;
        for (size_t i = 0; i < accepted.size(); ++i)
        {
            subs.push_back(listener.node.createSubscriber<Pod>(
                topicFor(scenario), [&streams, i](const Pod& m) { streams[i].note(m.seq, m.via); },
                accepting(accepted[i])));
        }
        listener.spin();
        runChild(exe, role, scenario, 1800);
        std::this_thread::sleep_for(100ms);
        listener.finish();
        return streams;
    }

    bool good(const Stream& s, char via, size_t at_least = 100)
    {
        return s.seqs.size() >= at_least && s.allVia(via) && s.disorder() == 0 && s.corrupt == 0;
    }
}

int main(int argc, char** argv)
{
    if (argc == 4)
    {
        const int scenario = std::atoi(argv[2]);
        std::thread([] {
            std::this_thread::sleep_for(30s);
            std::cerr << "\n  child watchdog: still running after 30 s, aborting\n";
            std::_Exit(3);
        }).detach();
        return childMain(argv[1], scenario, std::atoi(argv[3]));
    }

    const std::string exe = argv[0];
    std::cout << "Encodings between processes\n";

    // This process has both encodings of Reading, and the one of Pod;
    // its subscribers narrow that down with their options.
    bindReading("ab");
    codec::bind<Pod>("test.encoding.Pod", PodAsB<Pod>::make());

    {
        std::cout << "[1] subscriber accepts one of the publisher's two ... " << std::flush;
        const auto s = listenReadings(exe, "reading:ab", 1, {{kB}});
        report(good(s[0], 'B'), s[0].summary());
    }
    {
        std::cout << "[2] nothing in common: not connected ... " << std::flush;
        int rc = -1;
        const auto s = listenReadings(exe, "reading:a", 2, {{kB}}, &rc);
        report(s[0].seqs.empty() && rc == 0,
               s[0].summary() + "; publisher process exit code " + std::to_string(rc));
    }
    {
        std::cout << "[3] two subscribers, two encodings ... " << std::flush;
        const auto s = listenReadings(exe, "reading:ab", 3, {{kA}, {kB}});
        report(good(s[0], 'A') && good(s[1], 'B'), s[0].summary() + "; " + s[1].summary());
    }
    {
        std::cout << "[4] network: the publisher's order decides ... " << std::flush;
        const auto ab = listenReadings(exe, "reading:ab", 4, {{kB, kA}});
        const auto ba = listenReadings(exe, "reading:ba", 4, {{kA, kB}});
        // Datagrams may be lost; on one machine hardly any are.
        report(good(ab[0], 'A') && good(ba[0], 'B'), ab[0].summary() + "; " + ba[0].summary());
    }
    {
        std::cout << "[5] network, large messages: one encoding per connection ... " << std::flush;
        const auto s = listenReadings(exe, "big:ab", 5, {{kA}, {kB}});
        report(good(s[0], 'A', 20) && good(s[1], 'B', 20), s[0].summary() + "; " + s[1].summary());
    }
    {
        std::cout << "[6] another layout of the struct ... " << std::flush;
        // With an encoding bound on both sides the bytes are not exchanged,
        // the bound one is; with nothing else, the two do not connect.
        const auto bound = listenPods(exe, "grown", 6, {{}});
        const auto bare  = listenPods(exe, "grown-bare", 16, {{codec::Format::Native}});
        report(good(bound[0], 'B') && bare[0].seqs.empty(), bound[0].summary() + "; without it " + bare[0].summary());
    }
    {
        std::cout << "[7] own bytes on one machine, bound encoding between machines ... " << std::flush;
        const auto local = listenPods(exe, "pod", 7, {{}});
        const auto remote = listenPods(exe, "pod", 17, {{}});
        report(good(local[0], 'N') && good(remote[0], 'B'), local[0].summary() + "; " + remote[0].summary());
    }
    {
        std::cout << "[8] loaned messages, subscribers of both kinds ... " << std::flush;
        const auto s = listenPods(exe, "pod-loan", 8, {{codec::Format::Native}, {kB}});
        report(good(s[0], 'N') && good(s[1], 'B'), s[0].summary() + "; " + s[1].summary());
    }

    std::cout << (failures == 0 ? "\nAll tests passed!\n" : "\nFAILED\n");
    return failures == 0 ? 0 : 1;
}
