/**
 * @file net_path_test.cpp
 * @brief Publisher and subscriber connected over the network transport (UDP
 *        for small messages, TCP for large and Reliable ones), end to end
 *        through the Node API.
 *
 * Two machines are what this path is for.  The test stands in for them with
 * two processes of one machine whose nodes are set up for that
 * (NodeOptions::Network::loopbackForTesting): endpoints of different processes then
 * connect over sockets on 127.0.0.1 instead of shared memory.  Where the
 * machine has a registry (Windows, Linux) they find each other through it and
 * no multicast is used; on Android, which has none, multicast on the loopback
 * interface.  Nothing is opened to the outside, so no firewall has anything
 * to ask.
 *
 *   1  small messages, datagrams
 *   2  messages too large for a datagram, over TCP
 *   3  a Reliable publisher: every message over TCP, none missing
 *   4  the publisher goes away and comes back
 *   5  the other way round: subscriber process, publisher here
 *   6  the connection is reset (not closed): the subscriber connects again
 *   7  stop() while a Reliable publish() waits for a frozen subscriber: both return at once
 *   8  two frozen subscribers: one publish() waits max_blocking_time once, not once each
 *   9  while a publish() waits, a new subscriber is still found and counted
 *  10  a subscriber that could not open its datagram socket still gets what goes by TCP
 *  11  datagrams that overtake each other are not lost; missing ones are, after 50 ms (publishers played by hand)
 *  12  three subscribers of one node in the other process share the datagrams and the TCP connection
 *  13  a publisher discovery never tells of: delivered and counted; what is kept for it goes after 10 s of silence
 */
#include <algorithm>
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
#include <lux/communication/detail/Hash.hpp>
#include <lux/communication/PeerMatching.hpp>                  // private headers: scenario 6 plays a publisher
#include <lux/communication/discovery/DiscoveryService.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/transport/Handshake.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#pragma comment(lib, "Ws2_32.lib")
#else
#include <signal.h>
#include <sys/socket.h>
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
        int32_t origin;
    };

    /// Larger than PublisherOptions::network.large_message_threshold, so it travels by TCP.
    constexpr size_t kBigBytes = 200 * 1024;
    struct BigMsg
    {
        int32_t seq;
        uint8_t data[kBigBytes];
    };

    uint8_t bigByte(int32_t seq, size_t i) { return static_cast<uint8_t>(seq * 31 + static_cast<int32_t>(i)); }

    void fillBig(BigMsg& m, int32_t seq)
    {
        m.seq = seq;
        for (size_t i = 0; i < kBigBytes; ++i)
            m.data[i] = bigByte(seq, i);
    }

    bool bigIntact(const BigMsg& m)
    {
        for (size_t i = 0; i < kBigBytes; ++i)
            if (m.data[i] != bigByte(m.seq, i))
                return false;
        return true;
    }

    constexpr size_t kDomain = 950;
    constexpr auto kPeriod = 5ms;

    std::string topicFor(int scenario) { return "net/path/" + std::to_string(scenario); }

    comm::NodeOptions networked()
    {
        comm::NodeOptions opts;
        opts.reach = comm::Reach::Network;
        // In every process of the test: the processes of this machine
        // talk over the network, on loopback.
        opts.network = comm::NodeOptions::Network::loopbackForTesting();
        return opts;
    }

    // ── Publisher roles ─────────────────────────────────────────────────────

    template <typename KeepGoing>
    void publishSmall(int scenario, const comm::PublisherOptions& opts, int32_t origin, KeepGoing&& keep_going)
    {
        comm::Domain domain(kDomain);
        comm::Node node("net_pub", domain, networked());
        auto pub = node.createPublisher<Msg>(topicFor(scenario), opts);
        int32_t seq = 0;
        while (keep_going())
        {
            pub->publish(Msg{seq++, origin});
            std::this_thread::sleep_for(kPeriod);
        }
    }

    template <typename KeepGoing>
    void publishBig(int scenario, KeepGoing&& keep_going)
    {
        comm::Domain domain(kDomain);
        comm::Node node("net_pub", domain, networked());
        auto pub = node.createPublisher<BigMsg>(topicFor(scenario));
        auto msg = std::make_shared<BigMsg>();
        int32_t seq = 0;
        while (keep_going())
        {
            fillBig(*msg, seq++);
            pub->publish(*msg);
            std::this_thread::sleep_for(kPeriod * 4);
        }
    }

    // ── Subscriber side ─────────────────────────────────────────────────────

    /// What a subscriber saw of one stream.  Filled on the executor thread,
    /// read once that thread has stopped.
    struct Stream
    {
        std::vector<int32_t> seqs;
        int corrupt = 0;

        /// Sequence numbers that go back or repeat.
        int disorder() const
        {
            int n = 0;
            for (size_t i = 1; i < seqs.size(); ++i)
                if (seqs[i] <= seqs[i - 1])
                    ++n;
            return n;
        }
        /// Numbers missing between the first and the last received.
        int missing() const
        {
            if (seqs.empty())
                return 0;
            return (seqs.back() - seqs.front() + 1) - static_cast<int>(seqs.size());
        }
    };

    /// A node with its executor spinning on a thread of its own.
    struct Listener
    {
        comm::Domain domain{kDomain};
        comm::Node node;
        comm::SingleThreadedExecutor exec;
        std::thread thread;

        explicit Listener(const comm::NodeOptions& opts = networked()) : node("net_sub", domain, opts) {}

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

    /// Listen to small messages for @p duration; returns what arrived, per origin.
    std::vector<Stream> listenSmall(int scenario, milliseconds duration, int origins = 1)
    {
        std::vector<Stream> streams(static_cast<size_t>(origins));
        Listener listener;
        auto sub = listener.node.createSubscriber<Msg>(topicFor(scenario), [&](const Msg& m) {
            if (m.origin >= 0 && m.origin < origins)
                streams[static_cast<size_t>(m.origin)].seqs.push_back(m.seq);
        });
        listener.spin();
        std::this_thread::sleep_for(duration);
        listener.finish();
        return streams;
    }

    /// Wait for the other process's endpoint on @p scenario's topic and say
    /// whether it announced a network port.  An endpoint whose sockets could
    /// not be opened announces none, and the two processes then quietly use
    /// shared memory — which would pass every check below without testing
    /// what this file is about.
    bool peerIsNetworked(int scenario, comm::discovery::Role role)
    {
        auto service = comm::discovery::DiscoveryService::getInstance(kDomain);
        if (!service)
            return false;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto peers = (*service)->lookup(topicFor(scenario), role);
            if (!peers.empty())
            {
                for (const auto& peer : peers)
                    if (peer.net_port == 0)
                        return false;
                return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

    // ── A publisher played by hand (scenario 6) ─────────────────────────────

    /// Take a subscriber's connection and accept its handshake, within
    /// @p within.  An invalid socket when none came.
    comm::platform::TcpSocket greetOne(comm::platform::TcpListener& listener, milliseconds within)
    {
        const auto until = std::chrono::steady_clock::now() + within;
        comm::platform::TcpSocket sock;
        while (!sock.isValid() && std::chrono::steady_clock::now() < until)
        {
            sock = listener.accept();
            if (!sock.isValid())
                std::this_thread::sleep_for(2ms);
        }
        if (!sock.isValid())
            return sock;

        comm::transport::HandshakeRequest request{};
        size_t got = 0;
        while (got < sizeof request && std::chrono::steady_clock::now() < until)
        {
            const int n = sock.tryRecv(reinterpret_cast<char*>(&request) + got, sizeof request - got);
            if (n < 0)
                return {};
            if (n == 0)
                std::this_thread::sleep_for(1ms);
            else
                got += static_cast<size_t>(n);
        }
        comm::transport::HandshakeResponse response{};
        response.accepted = 1;
        if (got < sizeof request || sock.trySend(&response, sizeof response) != static_cast<int>(sizeof response))
            return {};
        return sock;
    }

    /// Close @p sock with a reset, as a connection that broke on the way
    /// looks to the other end (not an orderly close).
    void resetConnection(comm::platform::TcpSocket& sock)
    {
        linger no_linger{};
        no_linger.l_onoff = 1;
        no_linger.l_linger = 0;
        setsockopt(sock.nativeFd(), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&no_linger),
                   sizeof no_linger);
        sock.close();
    }

    // ── Process plumbing ────────────────────────────────────────────────────

    int runChild(const std::string& exe, const char* role, int scenario, int ms)
    {
        std::string cmd = "\"" + exe + "\" " + role + " " + std::to_string(scenario) + " " + std::to_string(ms);
#ifdef _WIN32
        cmd = "\"" + cmd + "\""; // cmd.exe strips one outer pair of quotes
#endif
        return std::system(cmd.c_str());
    }

    int childMain(const std::string& role, int scenario, int ms)
    {
        const auto until = std::chrono::steady_clock::now() + milliseconds{ms};
        auto time_left = [&] { return std::chrono::steady_clock::now() < until; };

        if (role == "pub")
        {
            publishSmall(scenario, {}, 0, time_left);
            return 0;
        }
        if (role == "reliable")
        {
            comm::PublisherOptions opts;
            opts.qos.reliability = comm::Reliability::Reliable;
            publishSmall(scenario, opts, 0, time_left);
            return 0;
        }
        if (role == "big")
        {
            publishBig(scenario, time_left);
            return 0;
        }
        if (role == "sub")
        {
            // Exit code: 0 when enough arrived in order, else what was wrong.
            const auto streams = listenSmall(scenario, milliseconds{ms});
            const Stream& s = streams[0];
            if (s.seqs.size() < static_cast<size_t>(ms / 50))
                return 10;
            return s.disorder() == 0 ? 0 : 11;
        }
        if (role == "idle")
        {
            // Subscribed, whatever arrives.
            Listener listener;
            auto sub = listener.node.createSubscriber<Msg>(topicFor(scenario), [](const Msg&) {});
            listener.spin();
            std::this_thread::sleep_for(milliseconds{ms});
            listener.finish();
            return 0;
        }
        if (role == "threesubs")
        {
            // Scenario 12: three subscribers of one node for each of a small
            // and a large message.  Exit code: 0 when each got enough, in
            // order, intact.
            Listener listener;
            Stream little[3], large[3];
            std::vector<std::shared_ptr<comm::Subscriber<Msg>>> smalls;
            std::vector<std::shared_ptr<comm::Subscriber<BigMsg>>> bigs;
            for (int i = 0; i < 3; ++i)
            {
                smalls.push_back(listener.node.createSubscriber<Msg>(
                    topicFor(scenario), [&, i](const Msg& m) { little[i].seqs.push_back(m.seq); }));
                bigs.push_back(listener.node.createSubscriber<BigMsg>(
                    topicFor(scenario) + "/big",
                    [&, i](std::shared_ptr<BigMsg> m)
                    {
                        large[i].seqs.push_back(m->seq);
                        if (!bigIntact(*m))
                            ++large[i].corrupt;
                    }));
            }
            listener.spin();
            std::this_thread::sleep_for(milliseconds{ms});
            listener.finish();
            for (int i = 0; i < 3; ++i)
            {
                if (little[i].seqs.size() < static_cast<size_t>(ms / 50) || little[i].disorder() != 0)
                    return 30 + i;
                if (large[i].seqs.size() < static_cast<size_t>(ms / 400) || large[i].corrupt != 0 ||
                    large[i].disorder() != 0)
                    return 40 + i;
            }
            return 0;
        }
        if (role == "fakepub" || role == "ghostpub")
        {
            // Publishers played by hand: frames sent straight to the
            // subscriber's node, a step every `ms` milliseconds.
            //   fakepub   two of them, announced, without a listener (scenario 11)
            //   ghostpub  one that discovery never tells of: there is no
            //             record of it anywhere, only its datagrams (scenario 13)
            const bool ghost = role == "ghostpub";
            comm::Domain domain(kDomain);
            comm::Node node("net_fakepub", domain, networked());
            auto service = comm::discovery::DiscoveryService::getInstance(kDomain);
            if (!service)
                return 20;
            const auto type = comm::detail::messageType<Msg>();
            comm::discovery::TopicEndpoint fake;
            fake.topic_name = topicFor(scenario);
            fake.type_name = type.name;
            fake.type_hash = type.hash;
            fake.role = comm::discovery::Role::Publisher;
            fake.encodings = comm::detail::announcedEncodings(comm::detail::codecsOf<Msg>());
            fake.node = node.index();
            fake.networked = true;
            comm::discovery::EndpointId first, second;
            if (!ghost)
            {
                first = (*service)->announce(fake);
                second = (*service)->announce(fake);
            }

            // Where the subscriber's node takes datagrams, and in what.
            comm::discovery::TopicEndpoint sub;
            const auto give_up = std::chrono::steady_clock::now() + 5s;
            while (sub.net_port == 0 && std::chrono::steady_clock::now() < give_up)
            {
                for (const auto& s : (*service)->lookup(topicFor(scenario), comm::discovery::Role::Subscriber))
                    if (s.net_port != 0)
                        sub = s;
                std::this_thread::sleep_for(5ms);
            }
            if (sub.net_port == 0)
                return 21;
            const uint64_t encoding = comm::codec::choose(fake.encodings, sub.encodings, false).value();
            const uint64_t topic_hash = comm::detail::fnv1a_64(topicFor(scenario));

            comm::platform::UdpSocket sock;
            if (!sock.bind(comm::platform::Ipv4Endpoint{{127, 0, 0, 1}, 0}))
                return 22;
            const comm::platform::Ipv4Endpoint to{{127, 0, 0, 1}, sub.net_port};
            auto send = [&](const comm::discovery::EndpointId& from, uint32_t seq)
            {
                struct
                {
                    comm::transport::FrameHeader hdr;
                    Msg msg;
                } frame{};
                frame.hdr.topic_hash = topic_hash;
                frame.hdr.publisher = from.tag();
                frame.hdr.sequence = seq;
                frame.hdr.encoding = encoding;
                frame.hdr.payload_size = sizeof(Msg);
                frame.msg = Msg{static_cast<int32_t>(seq), 0};
                (void)sock.sendTo(&frame, sizeof frame, to);
            };

            if (ghost)
            {
                // Nobody's endpoint: this process, an index it never gave out.
                const comm::discovery::EndpointId nobody{sub.id.machine, comm::platform::currentProcess(),
                                                         0x7FFF0000u};
                send(nobody, 1);
                send(nobody, 2);
                std::this_thread::sleep_for(milliseconds{ms});
                send(nobody, 10); // 3 to 9 never come
                // Long enough for the subscriber to let go of what it kept for us
                // (ten seconds after the last datagram: Inbox::kUnknownPublisherIdleNs) ...
                std::this_thread::sleep_for(10s + 1500ms);
                // ... so that these are a publisher's first, not forty that went missing.
                send(nobody, 50);
                send(nobody, 51);
                std::this_thread::sleep_for(milliseconds{ms});
                return 0;
            }

            std::this_thread::sleep_for(500ms); // the subscriber finds us
            send(first, 1);
            send(first, 3);
            send(first, 2);
            std::this_thread::sleep_for(milliseconds{ms});
            send(second, 1);
            send(second, 3);
            std::this_thread::sleep_for(milliseconds{ms});
            send(second, 2);
            send(second, 3);
            std::this_thread::sleep_for(milliseconds{ms});
            (*service)->withdraw(first);
            (*service)->withdraw(second);
            return 0;
        }
        if (role == "idlebig")
        {
            Listener listener;
            auto sub = listener.node.createSubscriber<BigMsg>(topicFor(scenario), [](std::shared_ptr<BigMsg>) {});
            listener.spin();
            std::this_thread::sleep_for(milliseconds{ms});
            listener.finish();
            return 0;
        }
        return 2;
    }

    // ── Frozen subscribers (scenarios 7–9) ──────────────────────────────────

    /// Freeze / thaw every thread of another process, as a debugger does.
    bool setProcessStopped(uint32_t pid, bool stopped)
    {
#ifdef _WIN32
        using NtCall = LONG(NTAPI*)(HANDLE);
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        auto call = reinterpret_cast<NtCall>(reinterpret_cast<void*>(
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

    /// The processes of the subscribers on @p scenario's topic other than
    /// this one, once there are @p n of them (at most 5 s).
    std::vector<uint32_t> subscriberPids(int scenario, size_t n)
    {
        std::vector<uint32_t> pids;
        auto service = comm::discovery::DiscoveryService::getInstance(kDomain);
        if (!service)
            return pids;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            pids.clear();
            for (const auto& peer : (*service)->lookup(topicFor(scenario), comm::discovery::Role::Subscriber))
            {
                const uint32_t pid = peer.id.process.pid;
                if (pid != comm::platform::currentPid() && std::find(pids.begin(), pids.end(), pid) == pids.end())
                    pids.push_back(pid);
            }
            if (pids.size() >= n)
                return pids;
            std::this_thread::sleep_for(10ms);
        }
        return pids;
    }

    template <typename Pub>
    bool waitForSubscribers(const Pub& pub, size_t n, milliseconds within)
    {
        const auto deadline = std::chrono::steady_clock::now() + within;
        while (pub.interProcessSubscriberCount() < n)
        {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }

    int64_t nowMs()
    {
        return std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    /// Large Reliable messages, published one after the other on a thread of
    /// its own, with how long each publish() takes.
    template <typename Pub>
    struct PublishLoop
    {
        Pub& pub;
        std::atomic<int64_t> since_ms{0}; ///< when the publish() under way began; 0 = none
        std::atomic<int64_t> longest_ms{0};
        std::atomic<bool> done{false};
        std::thread thread;

        explicit PublishLoop(Pub& p) : pub(p)
        {
            thread = std::thread([this] {
                auto msg = std::make_shared<BigMsg>();
                int32_t seq = 0;
                while (!done.load())
                {
                    fillBig(*msg, seq++);
                    const int64_t t0 = nowMs();
                    since_ms.store(t0);
                    pub.publish(*msg);
                    since_ms.store(0);
                    const int64_t took = nowMs() - t0;
                    if (took > longest_ms.load())
                        longest_ms.store(took);
                }
            });
        }
        ~PublishLoop() { finish(); }

        /// Until a publish() has been waiting for @p waited (at most @p within).
        bool waitBlocked(milliseconds waited, milliseconds within)
        {
            const int64_t give_up = nowMs() + within.count();
            while (nowMs() < give_up)
            {
                const int64_t since = since_ms.load();
                if (since != 0 && nowMs() - since >= waited.count())
                    return true;
                std::this_thread::sleep_for(5ms);
            }
            return false;
        }
        /// How long until no publish() is under way (at most @p within); -1 if never.
        int64_t msUntilIdle(milliseconds within)
        {
            const int64_t start = nowMs();
            while (nowMs() - start < within.count())
            {
                if (since_ms.load() == 0)
                    return nowMs() - start;
                std::this_thread::sleep_for(1ms);
            }
            return -1;
        }
        void finish()
        {
            done.store(true);
            if (thread.joinable())
                thread.join();
        }
    };

    struct ReliableBig
    {
        comm::Domain domain{kDomain};
        comm::Node node{"net_pub", domain, networked()};
        std::shared_ptr<comm::Publisher<BigMsg>> pub;

        ReliableBig(int scenario, milliseconds max_blocking_time)
        {
            comm::PublisherOptions opts;
            opts.qos.reliability = comm::Reliability::Reliable;
            opts.qos.max_blocking_time = max_blocking_time;
            pub = node.createPublisher<BigMsg>(topicFor(scenario), opts);
        }
    };

    int failures = 0;

    void report(bool ok, const std::string& detail)
    {
        std::cout << (ok ? "OK" : "FAILED") << "  (" << detail << ")\n";
        if (!ok)
            ++failures;
    }
}

int main(int argc, char** argv)
{
    if (argc == 4)
    {
        std::thread([] {
            std::this_thread::sleep_for(30s);
            std::cerr << "\n  child watchdog: still running after 30 s, aborting\n";
            std::_Exit(3);
        }).detach();
        return childMain(argv[1], std::atoi(argv[2]), std::atoi(argv[3]));
    }

    const std::string exe = argv[0];
    std::cout << "Network path (loopback)\n";

    // ── 1: small messages go as datagrams ──
    {
        std::cout << "[1] small messages ... " << std::flush;
        std::thread child([&] { runChild(exe, "pub", 1, 2500); });
        bool networked = false;
        std::thread probe([&] { networked = peerIsNetworked(1, comm::discovery::Role::Publisher); });
        const auto streams = listenSmall(1, 2000ms);
        probe.join();
        child.join();
        const Stream& s = streams[0];
        // Datagrams may be lost; on one machine hardly any are.
        report(networked && s.seqs.size() >= 40 && s.disorder() == 0 &&
                   s.missing() * 10 <= static_cast<int>(s.seqs.size()),
               std::to_string(s.seqs.size()) + " received, " + std::to_string(s.missing()) + " missing, " +
                   std::to_string(s.disorder()) + " out of order" + (networked ? "" : "; NOT over the network"));
    }

    // ── 2: large messages go over TCP ──
    {
        std::cout << "[2] messages too large for a datagram ... " << std::flush;
        Stream s;
        Listener listener;
        auto sub = listener.node.createSubscriber<BigMsg>(topicFor(2), [&](std::shared_ptr<BigMsg> m) {
            s.seqs.push_back(m->seq);
            if (!bigIntact(*m))
                ++s.corrupt;
        });
        listener.spin();
        std::thread child([&] { runChild(exe, "big", 2, 2500); });
        const bool networked = peerIsNetworked(2, comm::discovery::Role::Publisher);
        child.join();
        listener.finish();
        report(networked && s.seqs.size() >= 20 && s.corrupt == 0 && s.disorder() == 0 && s.missing() == 0,
               std::to_string(s.seqs.size()) + " received, " + std::to_string(s.corrupt) + " corrupt, " +
                   std::to_string(s.missing()) + " missing" + (networked ? "" : "; NOT over the network"));
    }

    // ── 3: a Reliable publisher uses TCP for everything ──
    {
        std::cout << "[3] Reliable publisher ... " << std::flush;
        std::thread child([&] { runChild(exe, "reliable", 3, 2500); });
        bool networked = false;
        std::thread probe([&] { networked = peerIsNetworked(3, comm::discovery::Role::Publisher); });
        const auto streams = listenSmall(3, 2000ms);
        probe.join();
        child.join();
        const Stream& s = streams[0];
        report(networked && s.seqs.size() >= 40 && s.disorder() == 0 && s.missing() == 0,
               std::to_string(s.seqs.size()) + " received, " + std::to_string(s.missing()) + " missing" +
                   (networked ? "" : "; NOT over the network"));
    }

    // ── 4: the publisher process ends, another one takes its place ──
    {
        std::cout << "[4] publisher leaves and another comes ... " << std::flush;
        std::vector<int32_t> seqs;      // the executor thread's until listener.finish()
        std::atomic<size_t> arrived{0}; // what this thread may look at meanwhile
        Listener listener;
        auto sub = listener.node.createSubscriber<Msg>(topicFor(4), [&](const Msg& m) {
            seqs.push_back(m.seq);
            arrived.fetch_add(1);
        });
        listener.spin();
        bool networked = true;
        size_t first = 0;
        for (int round = 0; round < 2; ++round)
        {
            std::thread child([&] { runChild(exe, "reliable", 4, 1200); });
            networked = peerIsNetworked(4, comm::discovery::Role::Publisher) && networked;
            child.join();
            std::this_thread::sleep_for(300ms); // the executor is idle by now: the publisher has gone
            if (round == 0)
                first = arrived.load();
        }
        listener.finish();
        const size_t second = seqs.size() - first;
        report(networked && first >= 20 && second >= 20,
               std::to_string(first) + " from the first, " + std::to_string(second) + " from the second" +
                   (networked ? "" : "; NOT over the network"));
    }

    // ── 5: publisher here, subscriber in the other process ──
    {
        std::cout << "[5] subscriber in the other process ... " << std::flush;
        std::atomic<bool> done{false};
        std::thread publisher([&] { publishSmall(5, {}, 0, [&] { return !done.load(); }); });
        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "sub", 5, 2000); });
        const bool networked = peerIsNetworked(5, comm::discovery::Role::Subscriber);
        child.join();
        done.store(true);
        publisher.join();
        report(networked && rc == 0, "subscriber process exit code " + std::to_string(rc) +
                                         (networked ? "" : "; NOT over the network"));
    }

    // ── 6: the connection is reset while the publisher is still there ──
    // A connection that breaks on the way — reset, not closed in order —
    // must not leave the subscriber holding a dead socket: it connects again,
    // as after any other loss.  The publisher is this process, played by
    // hand: it announces itself, greets the subscriber, resets the connection.
    {
        std::cout << "[6] connection reset: the subscriber connects again ... " << std::flush;
        Listener here; // its node keeps this process's discovery service, which announces the publisher
        comm::platform::TcpListener tcp;
        const bool listening = tcp.listen(comm::platform::Ipv4Endpoint{{127, 0, 0, 1}, 0});
        auto service = comm::discovery::DiscoveryService::getInstance(kDomain);
        const auto type = comm::detail::messageType<Msg>();
        comm::discovery::TopicEndpoint fake;
        fake.topic_name = topicFor(6);
        fake.type_name = type.name;
        fake.type_hash = type.hash;
        fake.role = comm::discovery::Role::Publisher;
        fake.encodings = comm::detail::announcedEncodings(comm::detail::codecsOf<Msg>());
        fake.net_port = tcp.localPort();
        const auto id = (*service)->announce(fake);

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "idle", 6, 5000); });
        auto first = greetOne(tcp, 5000ms);
        const bool connected = first.isValid();
        if (connected)
        {
            // A Ping, whose Pong is left unread: what an abrupt end of a
            // busy connection looks like.
            const auto ping = comm::transport::makeControlFrame(comm::transport::kFlagPing);
            (void)first.trySend(&ping, sizeof ping);
            std::this_thread::sleep_for(200ms);
            resetConnection(first);
        }
        // The subscriber tries again after half a second.
        const auto second = greetOne(tcp, 3000ms);
        (*service)->withdraw(id);
        child.join();
        report(listening && connected && second.isValid() && rc == 0,
               !connected          ? std::string("the subscriber never connected")
               : !second.isValid() ? std::string("no new connection within 3 s of the reset")
                                   : "subscriber process exit code " + std::to_string(rc));
    }

    // ── 7: stop() cuts short a publish() that waits for a frozen subscriber ──
    // max_blocking_time is how long a publish() may wait; stop() means
    // "no more", and neither it nor the publish() it interrupts waits that long.
    {
        std::cout << "[7] stop() while a publish() waits for a frozen subscriber ... " << std::flush;
        std::thread child([&] { runChild(exe, "idlebig", 7, 8000); });
        ReliableBig bench(7, 5000ms);
        const auto pids = subscriberPids(7, 1);
        bool frozen = false, blocked = false;
        int64_t stop_ms = -1, publish_ms = -1;
        if (pids.size() == 1 && waitForSubscribers(*bench.pub, 1, 3000ms))
        {
            std::this_thread::sleep_for(500ms); // its TCP connection
            frozen = setProcessStopped(pids[0], true);
            PublishLoop loop(*bench.pub);
            blocked = loop.waitBlocked(300ms, 10000ms);
            if (blocked)
            {
                const int64_t t0 = nowMs();
                bench.pub->stop();
                stop_ms = nowMs() - t0;
                publish_ms = loop.msUntilIdle(6000ms);
            }
            loop.finish();
            setProcessStopped(pids[0], false);
        }
        child.join();
        report(frozen && blocked && stop_ms >= 0 && stop_ms < 500 && publish_ms >= 0 && publish_ms < 500,
               !frozen    ? std::string("could not freeze the subscriber")
               : !blocked ? std::string("publish() never waited")
                          : "stop() took " + std::to_string(stop_ms) + " ms; the waiting publish() returned " +
                                std::to_string(publish_ms) + " ms after it");
    }

    // ── 8: two frozen subscribers cost one max_blocking_time, not two ──
    {
        std::cout << "[8] two frozen subscribers: a publish() waits max_blocking_time once ... " << std::flush;
        std::thread child_a([&] { runChild(exe, "idlebig", 8, 8000); });
        std::thread child_b([&] { runChild(exe, "idlebig", 8, 8000); });
        ReliableBig bench(8, 1000ms);
        const auto pids = subscriberPids(8, 2);
        bool frozen = false, blocked = false;
        int64_t longest = -1;
        if (pids.size() == 2 && waitForSubscribers(*bench.pub, 2, 3000ms))
        {
            std::this_thread::sleep_for(500ms);
            frozen = setProcessStopped(pids[0], true) && setProcessStopped(pids[1], true);
            PublishLoop loop(*bench.pub);
            blocked = loop.waitBlocked(300ms, 10000ms);
            std::this_thread::sleep_for(3000ms); // both given up by now, whichever way
            loop.finish();
            longest = loop.longest_ms.load();
            setProcessStopped(pids[0], false);
            setProcessStopped(pids[1], false);
        }
        child_a.join();
        child_b.join();
        report(frozen && blocked && longest >= 0 && longest < 1500,
               !frozen    ? std::string("could not freeze the subscribers")
               : !blocked ? std::string("publish() never waited")
                          : "longest publish() " + std::to_string(longest) + " ms; max_blocking_time 1000 ms");
    }

    // ── 9: a publish() that waits does not hold up discovery ──
    // A subscriber that turns up meanwhile is found, and counted, at once.
    {
        std::cout << "[9] a new subscriber is found while a publish() waits ... " << std::flush;
        std::thread child_a([&] { runChild(exe, "idlebig", 9, 9000); });
        ReliableBig bench(9, 4000ms);
        const auto pids = subscriberPids(9, 1);
        bool frozen = false, blocked = false, still_waiting = false;
        int64_t found_ms = -1;
        std::thread child_b;
        if (pids.size() == 1 && waitForSubscribers(*bench.pub, 1, 3000ms))
        {
            std::this_thread::sleep_for(500ms);
            frozen = setProcessStopped(pids[0], true);
            PublishLoop loop(*bench.pub);
            blocked = loop.waitBlocked(300ms, 10000ms);
            if (blocked)
            {
                const int64_t t0 = nowMs();
                child_b = std::thread([&] { runChild(exe, "idlebig", 9, 4000); });
                if (waitForSubscribers(*bench.pub, 2, 3500ms))
                    found_ms = nowMs() - t0;
                still_waiting = loop.since_ms.load() != 0;
            }
            setProcessStopped(pids[0], false);
            loop.finish();
        }
        if (child_b.joinable())
            child_b.join();
        child_a.join();
        report(frozen && blocked && found_ms >= 0 && found_ms < 2000 && still_waiting,
               !frozen    ? std::string("could not freeze the subscriber")
               : !blocked ? std::string("publish() never waited")
                          : (found_ms < 0 ? std::string("the new subscriber was not counted within 3.5 s")
                                          : "counted after " + std::to_string(found_ms) + " ms") +
                                (still_waiting ? "" : ", by when the publish() no longer waited"));
    }

    // ── 10: a subscriber without a datagram socket ──
    // Its port is taken, so it announces none; it still connects by TCP, and
    // gets what the publisher sends that way — large messages (and, from a
    // Reliable publisher, all of them).  It used to get nothing: without a
    // datagram address the publisher thought nobody was listening.
    {
        std::cout << "[10] subscriber without a datagram socket gets the large messages ... " << std::flush;
        comm::platform::UdpSocket taken;
        const bool holding = taken.bind(comm::platform::Ipv4Endpoint{{127, 0, 0, 1}, 0});
        Stream s;
        comm::NodeOptions node_opts = networked();
        node_opts.network.udp_port = taken.localPort();
        Listener listener(node_opts);
        auto sub = listener.node.createSubscriber<BigMsg>(
            topicFor(10),
            [&](std::shared_ptr<BigMsg> m) {
                s.seqs.push_back(m->seq);
                if (!bigIntact(*m))
                    ++s.corrupt;
            });
        listener.spin();
        std::thread child([&] { runChild(exe, "big", 10, 2500); });
        child.join();
        listener.finish();
        report(holding && s.seqs.size() >= 20 && s.corrupt == 0,
               std::to_string(s.seqs.size()) + " received, " + std::to_string(s.corrupt) + " corrupt" +
                   (holding ? "" : "; could not take a port"));
    }

    // ── 11: datagrams that overtake each other ──
    // One that turns up late is not lost; one that does not turn up is,
    // once it has had 50 ms; a duplicate changes nothing, nor does a
    // number that turns up after it was counted.  The publishers are played
    // by hand in the other process ("fakepub"): announced, then frames sent
    // straight to the subscriber's node, a step every 600 ms.
    {
        std::cout << "[11] datagrams out of order: lost only what never came ... " << std::flush;
        std::atomic<int>      received{0};
        std::atomic<uint64_t> reported{0};
        Listener listener;
        comm::SubscriberOptions opts;
        opts.on_message_lost = [&](uint64_t n) { reported.fetch_add(n); };
        auto sub = listener.node.createSubscriber<Msg>(
            topicFor(11), [&](const Msg&) { received.fetch_add(1); }, opts);
        listener.spin();

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "fakepub", 11, 600); });
        auto waitFor = [&](int n)
        {
            const auto until = std::chrono::steady_clock::now() + 5s;
            while (received.load() < n && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(1ms);
            return received.load() >= n;
        };

        // Publisher 1: 1, 3, 2 — nothing lost.
        const bool got_a = waitFor(3);
        std::this_thread::sleep_for(150ms);
        const uint64_t lost_a = sub->lostMessageCount();
        // Publisher 2: 1, 3 — 2 is lost, once it has had its 50 ms.
        const bool got_b = waitFor(5);
        std::this_thread::sleep_for(150ms);
        const uint64_t lost_b = sub->lostMessageCount();
        // Then 2 after all, and 3 again: neither takes it back.
        const bool got_c = waitFor(7);
        std::this_thread::sleep_for(150ms);
        const uint64_t lost_c = sub->lostMessageCount();

        child.join();
        listener.finish();
        report(rc == 0 && got_a && got_b && got_c && lost_a == 0 && lost_b == 1 && lost_c == 1 &&
                   reported.load() == 1,
               std::to_string(received.load()) + " received; lost after 1,3,2: " + std::to_string(lost_a) +
                   "; after 1,3: " + std::to_string(lost_b) + "; after a late 2 and a second 3: " +
                   std::to_string(lost_c) + "; reported " + std::to_string(reported.load()) +
                   "; publisher process exit code " + std::to_string(rc));
    }

    // ── 12: three subscribers of one node ──
    // They share what comes from the publisher: one copy of each datagram,
    // one TCP connection; each still gets everything, and is counted.
    {
        std::cout << "[12] three subscribers of one node share the channel ... " << std::flush;
        comm::Domain domain(kDomain);
        comm::Node node("net_pub", domain, networked());
        auto pub = node.createPublisher<Msg>(topicFor(12));
        auto big_pub = node.createPublisher<BigMsg>(topicFor(12) + "/big");
        auto big_msg = std::make_shared<BigMsg>();

        int rc = -1;
        std::atomic<bool> child_done{false};
        std::thread child([&] { rc = runChild(exe, "threesubs", 12, 2500); child_done.store(true); });
        size_t most = 0, most_big = 0;
        int32_t seq = 0;
        while (!child_done.load())
        {
            pub->publish(Msg{seq, 0});
            if (seq % 4 == 0)
            {
                fillBig(*big_msg, seq / 4);
                big_pub->publish(*big_msg);
            }
            ++seq;
            most = std::max(most, pub->interProcessSubscriberCount());
            most_big = std::max(most_big, big_pub->interProcessSubscriberCount());
            std::this_thread::sleep_for(kPeriod);
        }
        child.join();
        report(rc == 0 && most == 3 && most_big == 3,
               "subscriber process exit code " + std::to_string(rc) + ", counted " + std::to_string(most) +
                   " and " + std::to_string(most_big));
    }

    // ── 13: a publisher discovery never tells of ──
    // Its datagrams are delivered all the same (it may be one that discovery
    // is late with), and counted like anyone's.  But what is kept for it is
    // let go of once it has been silent for a while: when it sends again it
    // is a publisher heard for the first time, and the numbers in between
    // are nobody's loss.
    {
        std::cout << "[13] a publisher never discovered: its channel goes when it falls silent ... " << std::flush;
        std::atomic<int> received{0};
        Listener listener;
        auto sub = listener.node.createSubscriber<Msg>(topicFor(13), [&](const Msg&) { received.fetch_add(1); });
        listener.spin();

        int rc = -1;
        std::thread child([&] { rc = runChild(exe, "ghostpub", 13, 600); });
        auto waitFor = [&](int n, std::chrono::seconds within)
        {
            const auto until = std::chrono::steady_clock::now() + within;
            while (received.load() < n && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(1ms);
            return received.load() >= n;
        };

        // 1, 2, then 10: seven are lost, once they have had their 50 ms.
        const bool got_a = waitFor(3, 8s);
        std::this_thread::sleep_for(200ms);
        const uint64_t lost_a = sub->lostMessageCount();
        // A long silence, then 50 and 51.
        const bool got_b = waitFor(5, 20s);
        std::this_thread::sleep_for(200ms);
        const uint64_t lost_b = sub->lostMessageCount();

        child.join();
        listener.finish();
        report(rc == 0 && got_a && got_b && lost_a == 7 && lost_b == 7,
               std::to_string(received.load()) + " received; lost after 1, 2, 10: " + std::to_string(lost_a) +
                   "; after the silence and 50, 51: " + std::to_string(lost_b) +
                   "; publisher process exit code " + std::to_string(rc));
    }

    std::cout << (failures == 0 ? "\nAll tests passed!\n" : "\nFAILED\n");
    return failures == 0 ? 0 : 1;
}
