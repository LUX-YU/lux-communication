/**
 * @file unified_transport_test.cpp
 * @brief Phase 5 — Unified Transport integration test.
 *
 * Tests:
 *  1. PeerMatching: selectTransport, netAddressOf (same process, same machine, remote)
 *  2. IoThread register / unregister / poll callbacks
 *  3. Same-process pub/sub via unified Node (intra path)
 *  4. Multiple topics, multiple subscribers
 *  5. Executor integration (SingleThreadedExecutor + spinSome)
 *  6. Node stop() orderly shutdown
 *  7. Diagnostics: codes, the handler, WarnOnce
 *  8. FramePool and MessageCache: what messages from other processes are kept in
 */
#include <iostream>
#include <cassert>
#include <atomic>
#include <thread>
#include <chrono>
#include <vector>
#include <string>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <lux/communication/ChannelKind.hpp>
#include <lux/communication/PeerMatching.hpp>
#include <lux/communication/Diagnostics.hpp>
#include <lux/communication/Report.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/NodeOptions.hpp>
#include <lux/communication/IoThread.hpp>
#include <lux/communication/transport/IoReactor.hpp>
#include <lux/communication/transport/ShmWake.hpp>
#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/Node.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/Domain.hpp>
#include <lux/communication/detail/FramePool.hpp>
#include <lux/communication/detail/MessageCache.hpp>

#include <cstring>
#include <string>  // for HeapMsg
#include <optional>

namespace comm = lux::communication;

static int  tests_passed = 0;
static int  tests_failed = 0;

#define CHECK(cond, msg) \
    do { \
        if (cond) { ++tests_passed; } \
        else { ++tests_failed; std::cerr << "  FAIL: " << msg << "\n"; } \
    } while(0)

// ─── Test 1: PeerMatching ───────────────────────────────────────────────────

static void testPeerMatching()
{
    std::cout << "[PeerMatching] selectTransport() / netAddressOf() ... ";

    using comm::ChannelKind;
    using comm::Reach;
    using Choice = std::optional<ChannelKind>;

    // Machines are told apart by MachineId, not by name: two Android
    // devices are both "localhost", two machines may share a name.
    const comm::discovery::MachineId here{0x1111}, there{0x2222};

    comm::discovery::TopicEndpoint same_process;
    same_process.id       = {here, comm::platform::currentProcess(), 1};
    same_process.hostname = comm::platform::currentHostname();

    comm::discovery::TopicEndpoint same_machine = same_process;
    same_machine.id.process.pid += 9999;
    same_machine.hostname = "another-name-for-this-machine";

    comm::discovery::TopicEndpoint other_machine;
    other_machine.id           = {there, {42, 7}, 1};
    other_machine.hostname     = comm::platform::currentHostname(); // same name, other machine
    other_machine.net_port     = 9000;
    other_machine.net_address  = {192, 168, 1, 100}; // where its announcement came from

    // Our PID and start, on another machine: another process.
    comm::discovery::TopicEndpoint our_twin = other_machine;
    our_twin.id.process = comm::platform::currentProcess();

    comm::discovery::TopicEndpoint other_machine_no_address = other_machine;
    other_machine_no_address.net_port = 0;

    // Where the peer is  ×  how far we may reach.
    struct Case { const char* what; const comm::discovery::TopicEndpoint* peer; Reach reach; Choice expected; };
    const Case cases[] = {
        {"same process, Process → Intra",   &same_process,  Reach::Process, ChannelKind::Intra},
        {"same process, Machine → Intra",   &same_process,  Reach::Machine, ChannelKind::Intra},
        {"same process, Network → Intra",   &same_process,  Reach::Network, ChannelKind::Intra},

        {"same machine, Process → none",    &same_machine,  Reach::Process, std::nullopt},
        {"same machine, Machine → Shm",     &same_machine,  Reach::Machine, ChannelKind::Shm},
        {"same machine, Network → Shm",     &same_machine,  Reach::Network, ChannelKind::Shm},

        {"other machine, Process → none",   &other_machine, Reach::Process, std::nullopt},
        {"other machine, Machine → none",   &other_machine, Reach::Machine, std::nullopt},
        {"other machine, Network → Net",    &other_machine, Reach::Network, ChannelKind::Net},

        {"other machine without address → none",
         &other_machine_no_address, Reach::Network, std::nullopt},
        {"our PID on another machine, Network → Net",
         &our_twin, Reach::Network, ChannelKind::Net},
    };
    for (const auto& c : cases)
        CHECK(comm::selectTransport(*c.peer, comm::LocalSide{here, c.reach, {}}) == c.expected, c.what);

    // Testing the network path on one machine: its processes are reached
    // over the network when they announce a port, through shared memory
    // when they do not.
    {
        const comm::LocalSide test_net{here, Reach::Network, comm::NodeOptions::Network::loopbackForTesting()};
        comm::discovery::TopicEndpoint listening = same_machine;
        listening.net_port = 7000;
        CHECK(comm::selectTransport(listening, test_net) == Choice{ChannelKind::Net},
              "same machine, over the network for testing → Net");
        CHECK(comm::selectTransport(same_machine, test_net) == Choice{ChannelKind::Shm},
              "same machine, over the network for testing, no port → Shm");
        CHECK(comm::selectTransport(same_process, test_net) == Choice{ChannelKind::Intra},
              "same process, over the network for testing → Intra");

        // Where it is reached: this machine's nodes listen on loopback (or
        // every interface, reached at loopback, or the one named); another
        // machine where its announcement came from, never elsewhere.
        using comm::platform::Ipv4Endpoint;
        CHECK((comm::netAddressOf(listening, test_net) == Ipv4Endpoint{{127, 0, 0, 1}, 7000}),
              "this machine, loopback → 127.0.0.1");
        CHECK((comm::netAddressOf(listening, comm::LocalSide{here, Reach::Network, {}}) == Ipv4Endpoint{{127, 0, 0, 1}, 7000}),
              "this machine, every interface → 127.0.0.1");
        comm::NodeOptions::Network named;
        named.local_address = {10, 1, 2, 3};
        CHECK((comm::netAddressOf(listening, comm::LocalSide{here, Reach::Network, named}) == Ipv4Endpoint{{10, 1, 2, 3}, 7000}),
              "this machine, named interface → that address");
        CHECK((comm::netAddressOf(other_machine, test_net) == Ipv4Endpoint{{192, 168, 1, 100}, 9000}),
              "other machine → where it announced from");
        CHECK(!comm::netAddressOf(other_machine_no_address, test_net), "no port → nowhere");
        comm::discovery::TopicEndpoint unheard = other_machine;
        unheard.net_address = {};
        CHECK(!comm::netAddressOf(unheard, test_net), "other machine, address unknown → nowhere");
    }

    // Each level includes the previous one.
    CHECK(Reach::Process < Reach::Machine && Reach::Machine < Reach::Network,
          "Reach levels are ordered");

    // The default node talks to this machine only (no sockets).
    CHECK(comm::NodeOptions{}.reach == Reach::Machine, "default node reach is Machine");
    CHECK(comm::PublisherOptions{}.reach == Reach::Network &&
          comm::SubscriberOptions{}.reach == Reach::Network,
          "endpoint options add no restriction by default");

    std::cout << "OK (" << tests_passed << " checks)\n";
}
// ─── Test 1b: type identity without RTTI ────────────────────────────────────

namespace type_identity_test
{
    struct Plain { int32_t a; int32_t b; };          // name from the compiler
    struct Declared { int32_t a; int32_t b; };       // name pinned below
    struct DeclaredTwin { int32_t a; int32_t b; };   // same pinned name, same layout
    struct DeclaredBigger { int32_t a; int32_t b; int64_t c; }; // same name, other layout
    struct NotTrivial { std::string text; };
}
LUX_COMMUNICATION_MESSAGE_NAME(type_identity_test::Declared, "test/Declared");
LUX_COMMUNICATION_MESSAGE_NAME(type_identity_test::DeclaredTwin, "test/Declared");
LUX_COMMUNICATION_MESSAGE_NAME(type_identity_test::DeclaredBigger, "test/Declared");

// ─── Diagnostics ────────────────────────────────────────────────────────────

/// Collects the reports made while it exists, instead of printing them.
class CollectReports
{
public:
    struct Got
    {
        comm::DiagnosticCode code;
        comm::Severity       severity;
        std::string          node, topic, message, detail;
    };

    CollectReports()
    {
        previous_ = comm::setDiagnosticHandler([this](const comm::Diagnostic& d) {
            std::lock_guard<std::mutex> lock(mutex_);
            got_.push_back({d.code, d.severity, std::string(d.node), std::string(d.topic), std::string(d.message),
                            std::string(d.detail)});
        });
    }
    ~CollectReports() { comm::setDiagnosticHandler(std::move(previous_)); }

    std::vector<Got> take()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(got_, {});
    }

private:
    std::mutex              mutex_;
    std::vector<Got>        got_;
    comm::DiagnosticHandler previous_;
};

static void testDiagnostics()
{
    std::cout << "[Diagnostics] reports, the handler, WarnOnce ... ";
    int prior = tests_passed;

    using comm::DiagnosticCode;
    using comm::Severity;
    using namespace type_identity_test;
    using comm::messageTypeHash;
    using comm::detail::ownCodecs;

    // Every code has its text and name; the severity follows the code.
    bool complete = true;
    for (int i = 0; i <= static_cast<int>(DiagnosticCode::ClockMismatch); ++i)
    {
        const auto code = static_cast<DiagnosticCode>(i);
        complete = complete && !comm::messageOf(code).empty() && !comm::toString(code).empty();
    }
    CHECK(complete, "every code has a message and a name");
    CHECK(comm::toString(DiagnosticCode::SubscriberStalled) == "SubscriberStalled", "the name is the enumerator's");
    CHECK(comm::severityOf(DiagnosticCode::SubscriberProcessEnded) == Severity::Info &&
              comm::severityOf(DiagnosticCode::NetworkInsteadOfSharedMemory) == Severity::Info &&
              comm::severityOf(DiagnosticCode::SubscriberStalled) == Severity::Warning,
          "notes and warnings");

    // Reports reach the handler, naming whom they are about.
    {
        CollectReports reports;
        comm::discovery::TopicEndpoint peer;
        peer.role = comm::discovery::Role::Publisher;
        peer.type_hash = messageTypeHash<Declared>();
        peer.encodings = comm::detail::announcedEncodings(ownCodecs<Declared>());
        const auto bigger = comm::detail::announcedEncodings(ownCodecs<DeclaredBigger>());
        const comm::detail::About about{"node_a", "topic/x"};

        CHECK(!comm::acceptPeerType(messageTypeHash<Plain>(), "Plain", peer), "a peer of another type, quietly");
        CHECK(!comm::agreeEncoding(bigger, peer, comm::ChannelKind::Shm), "no encoding in common, quietly");
        CHECK(reports.take().empty(), "not asked to report: nothing reported");

        CHECK(!comm::acceptPeerType(messageTypeHash<Plain>(), "Plain", peer, &about), "a peer of another type");
        CHECK(!comm::agreeEncoding(bigger, peer, comm::ChannelKind::Shm, &about), "no encoding in common");
        const auto got = reports.take();
        CHECK(got.size() == 2 && got[0].code == DiagnosticCode::TypeMismatch &&
                  got[1].code == DiagnosticCode::NoCommonEncoding,
              "each reported, with its code");
        CHECK(got.size() == 2 && got[0].node == "node_a" && got[0].topic == "topic/x" &&
                  got[0].severity == Severity::Warning && got[0].message == comm::messageOf(DiagnosticCode::TypeMismatch) &&
                  got[0].detail.find("Plain") != std::string::npos,
              "with the node, the topic, the code's text and the particulars");
    }

    // From a real endpoint: options that ask for an encoding the message lacks.
    {
        CollectReports reports;
        comm::Domain domain(170);
        comm::NodeOptions opts;
        opts.network = comm::NodeOptions::Network::loopbackForTesting();
        comm::Node node("diag_node", domain, opts);
        comm::SubscriberOptions so;
        so.encodings = {static_cast<comm::codec::Format>(static_cast<uint8_t>(comm::codec::Format::User) + 1)};
        auto sub = node.createSubscriber<Declared>("diag/topic", [](const Declared&) {}, so);
        bool found = false;
        for (const auto& g : reports.take())
            found = found || (g.code == DiagnosticCode::EncodingUnavailable && g.node == "diag_node" &&
                              g.topic == "diag/topic");
        CHECK(found || node.reach() == comm::Reach::Process,
              "an endpoint reports what its options ask for and the message does not have");
        sub.reset();
        node.stop();
    }

    // setDiagnosticHandler() hands back the one it replaces; empty is the default.
    {
        auto first = comm::setDiagnosticHandler([](const comm::Diagnostic&) {});
        CHECK(!first, "the default is no handler (stderr)");
        auto mine = comm::setDiagnosticHandler({});
        CHECK(static_cast<bool>(mine), "replacing returns the one replaced");
    }

    // Replacing a handler waits for the calls of it under way.
    {
        std::atomic<bool> inside{false}, finished{false};
        comm::setDiagnosticHandler([&](const comm::Diagnostic&) {
            inside.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            finished.store(true);
        });
        std::thread reporter([] { comm::detail::report(DiagnosticCode::RegistryFull, {"n", "t"}); });
        while (!inside.load())
            std::this_thread::yield();
        comm::setDiagnosticHandler({});
        const bool waited = finished.load();
        reporter.join();
        CHECK(waited, "setDiagnosticHandler() returns once a call of the old one has ended");
    }

    // A report made inside the handler goes to stderr, not back into it; what
    // the handler throws does not come out of the library.
    {
        std::atomic<int> calls{0};
        comm::setDiagnosticHandler([&](const comm::Diagnostic&) {
            calls.fetch_add(1);
            comm::detail::report(DiagnosticCode::RegistryFull, {"inner", "(this line is expected)"});
            throw std::runtime_error("from the handler");
        });
        bool threw = false;
        try
        {
            comm::detail::report(DiagnosticCode::RegistryFull, {"outer", "t"});
        }
        catch (...)
        {
            threw = true;
        }
        comm::setDiagnosticHandler({});
        CHECK(calls.load() == 1 && !threw, "no recursion into the handler, nothing thrown through");
    }

    // WarnOnce: once until rearmed; one winner among racing threads.
    {
        comm::detail::WarnOnce once;
        const bool a = once.first();
        const bool b = once.first();
        CHECK(a && !b, "first() once while it lasts");

        // A condition that clears and comes back: reported again only once
        // the interval since the last report has passed, with the count of
        // comebacks held back meanwhile.
        comm::detail::WarnOnce flap(200'000'000); // 200 ms
        uint64_t again = 99;
        CHECK(flap.first(again) && again == 0, "the start is reported");
        int held_back = 0;
        for (int i = 0; i < 1000; ++i) // full, room, full, room ... within the interval
        {
            flap.rearm();
            if (flap.first(again))
                held_back = -1000000;
            else
                ++held_back;
        }
        CHECK(held_back == 1000, "comebacks within the interval are not reported");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        CHECK(flap.first(again) && again == 1000, "a held-back comeback that lasts is reported after the interval, with the count");
        CHECK(!flap.first(again), "and not again while it lasts");
        flap.rearm();
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        CHECK(flap.first(again) && again == 0, "a comeback after the interval is reported at once");
        flap.rearm();
        CHECK(!flap.first(again), "held back again");
        flap.rearm(); // cleared before the interval: nothing left to report
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        uint64_t later = 0;
        CHECK(flap.first(later) && later == 1, "the next start counts the one that cleared unreported");
        CHECK(comm::detail::WarnOnce::since(0).empty() && !comm::detail::WarnOnce::since(3).empty(), "since()");

        comm::detail::WarnOnce race;
        std::atomic<int> winners{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t)
            threads.emplace_back([&] {
                for (int i = 0; i < 10000; ++i)
                    if (race.first())
                        winners.fetch_add(1);
            });
        for (auto& t : threads)
            t.join();
        CHECK(winners.load() == 1, "8 threads, one report");
    }

    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

static void testTypeIdentity()
{
    std::cout << "[TypeIdentity] Testing message names / hashes ... ";
    int prior = tests_passed;

    using namespace type_identity_test;
    using comm::messageName;
    using comm::messageTypeHash;

    // Default: the compiler's spelling, via lux-cxx (no RTTI involved).
    CHECK(messageName<Plain>() == lux::cxx::type_name<Plain>(), "default name is lux::cxx::type_name");
    CHECK(messageName<Plain>().find("Plain") != std::string_view::npos, "default name is readable");

    // Declared: exactly what was written, in every build.
    CHECK(messageName<Declared>() == "test/Declared", "declared name is used verbatim");

    // The hash follows the name…
    CHECK(messageTypeHash<Plain>() == messageTypeHash<Plain>(), "hash is stable");
    CHECK(messageTypeHash<Plain>() != messageTypeHash<Declared>(), "different names hash differently");
    CHECK(messageTypeHash<Declared>() == messageTypeHash<DeclaredTwin>(),
          "same declared name and layout → same hash");
    // …and the name alone: how a message is laid out or written is the
    // business of its encodings.
    CHECK(messageTypeHash<Declared>() == messageTypeHash<DeclaredBigger>(),
          "same name → same hash, whatever the layout");
    CHECK(messageTypeHash<NotTrivial>() == comm::detail::fnv1a_64(messageName<NotTrivial>()),
          "the hash is the hash of the name");

    // A struct's own bytes are an encoding whose fingerprint follows the layout.
    using comm::detail::ownCodecs;
    CHECK(ownCodecs<Declared>().size() == 1 && ownCodecs<Declared>()[0].id.format() == comm::codec::Format::Native,
          "a plain struct has its bytes as its encoding");
    CHECK(ownCodecs<Declared>()[0].id == ownCodecs<DeclaredTwin>()[0].id, "same layout → same encoding");
    CHECK(ownCodecs<Declared>()[0].id != ownCodecs<DeclaredBigger>()[0].id, "other layout → other encoding");
    CHECK(ownCodecs<NotTrivial>().empty(), "a struct with a string has no encoding of its own");
    // The value itself (size 16, alignment 8, little endian): what two builds
    // compare.  It must not change when only the library's code does.
    CHECK(ownCodecs<DeclaredBigger>()[0].id ==
              comm::codec::EncodingId(comm::codec::Format::Native, 0x63c99118ba77ff6cull),
          "the fingerprint of a plain layout is the pinned one");

    // Peers are accepted when the hashes agree…
    comm::discovery::TopicEndpoint peer;
    peer.role = comm::discovery::Role::Publisher;
    peer.type_hash = messageTypeHash<Declared>();
    peer.encodings = comm::detail::announcedEncodings(ownCodecs<Declared>());
    CHECK(comm::acceptPeerType(messageTypeHash<DeclaredTwin>(), "test/Declared", peer),
          "matching type is accepted");
    CHECK(!comm::acceptPeerType(messageTypeHash<Plain>(), "Plain", peer),
          "mismatching type is refused");

    // …and connected when they share an encoding.
    const auto twin   = comm::detail::announcedEncodings(ownCodecs<DeclaredTwin>());
    const auto bigger = comm::detail::announcedEncodings(ownCodecs<DeclaredBigger>());
    CHECK(static_cast<bool>(comm::agreeEncoding(twin, peer, comm::ChannelKind::Shm)),
          "same layout: the bytes are exchanged");
    CHECK(!comm::agreeEncoding(bigger, peer, comm::ChannelKind::Shm),
          "other layout: nothing in common, not connected");
    CHECK(!comm::agreeEncoding(bigger, peer, comm::ChannelKind::Net),
          "nor between machines");

    // An endpoint's options choose among the encodings, and order them.
    {
        using comm::codec::Format;
        // Two formats a program might have registered.
        constexpr Format kPortable = Format::User;
        constexpr Format kAbsent   = static_cast<Format>(static_cast<uint8_t>(Format::User) + 1);
        std::vector<comm::codec::Codec> all = ownCodecs<Declared>();
        comm::codec::Codec other = all[0];
        other.id = comm::codec::EncodingId(kPortable, 0);
        all.push_back(other);

        CHECK(comm::detail::offeredCodecs({"n", "t"}, all, {}).size() == 2, "no options: everything is offered");
        const auto only = comm::detail::offeredCodecs({"n", "t"}, all, {kPortable});
        CHECK(only.size() == 1 && only[0].id.format() == kPortable, "options name the formats offered");
        const auto swapped = comm::detail::offeredCodecs({"n", "t"}, all, {kPortable, Format::Native});
        CHECK(swapped.size() == 2 && swapped[0].id.format() == kPortable, "in the order given");
        CollectReports reports;
        CHECK(comm::detail::offeredCodecs({"n", "t"}, all, {kAbsent}).empty(),
              "a format the message does not have is not offered");
        const auto got = reports.take();
        CHECK(got.size() == 1 && got[0].code == comm::DiagnosticCode::EncodingUnavailable,
              "and that is reported");
    }

    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── Test 2: IoThread register / unregister / fire ──────────────────────────

static void testIoThread()
{
    std::cout << "[IoThread] Testing register / unregister / poll ... ";
    int prior = tests_passed;

    comm::transport::IoReactor reactor;
    comm::NodeOptions nopts;
    nopts.shm.poll_interval = std::chrono::microseconds{500};

    comm::IoThread iot(reactor, nopts);

    std::atomic<int> poll_count{0};

    auto handle = iot.registerPoller([&poll_count]() {
        poll_count.fetch_add(1, std::memory_order_relaxed);
        return std::chrono::microseconds{500}; // call again in half a millisecond
    });
    CHECK(handle != 0, "registerPoller returns nonzero handle");

    iot.start();
    CHECK(iot.isRunning(), "IoThread running after start()");

    // Wait a bit for the poller to fire.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    int c1 = poll_count.load();
    CHECK(c1 > 0, "Poll callback fired at least once");

    // Unregister and verify count stabilizes.
    iot.unregisterPoller(handle);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    int c2 = poll_count.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    int c3 = poll_count.load();
    CHECK(c3 == c2, "After unregister, count stabilized");

    iot.stop();
    CHECK(!iot.isRunning(), "IoThread stopped");

    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// A poller may register and remove pollers (itself included) from inside a
// round: they run without the list's lock.  Removed from another thread, one
// is not running any more when unregisterPoller() returns.
static void testIoThreadPollersChangingPollers()
{
    std::cout << "[IoThread] Pollers that add and remove pollers ... ";
    int prior = tests_passed;

    comm::transport::IoReactor reactor;
    comm::IoThread iot(reactor);

    std::atomic<int> added_ran{0}, victim_ran{0}, self_ran{0};
    std::atomic<bool> done{false};
    uint64_t added = 0;
    const uint64_t victim = iot.registerPoller([&] {
        victim_ran.fetch_add(1);
        return std::chrono::microseconds{1000};
    });
    std::atomic<uint64_t> self{0};
    self = iot.registerPoller([&] {
        // Once: add a poller, remove another, then remove itself.
        if (self_ran.fetch_add(1) == 0)
        {
            while (self.load() == 0) // its own handle: returned to the caller as it may already run
                std::this_thread::yield();
            added = iot.registerPoller([&] {
                added_ran.fetch_add(1);
                return std::chrono::microseconds{1000};
            });
            iot.unregisterPoller(victim);
            iot.unregisterPoller(self.load());
            done.store(true);
        }
        return std::chrono::microseconds{1000};
    });
    iot.start();

    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while ((!done.load() || added_ran.load() == 0) && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    CHECK(done.load(), "a poller registered and removed pollers from inside a round (no self-deadlock)");
    CHECK(added_ran.load() > 0, "the poller it added runs");
    const int victim_then = victim_ran.load(), self_then = self_ran.load();
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    CHECK(victim_ran.load() == victim_then && self_ran.load() == self_then, "those it removed run no more");

    // From another thread: once unregisterPoller() returns, it is not running.
    std::atomic<bool> in_poller{false};
    std::atomic<bool> unregistered{false};
    std::atomic<int>  after{0};
    const uint64_t slow = iot.registerPoller([&] {
        in_poller.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        if (unregistered.load())
            after.fetch_add(1);
        in_poller.store(false);
        return std::chrono::microseconds{0};
    });
    while (!in_poller.load())
        std::this_thread::yield();
    iot.unregisterPoller(slow);
    unregistered.store(true);
    const bool still = in_poller.load();
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK(!still && after.load() == 0, "removed from another thread: not running once unregisterPoller() returns");

    iot.unregisterPoller(added);
    iot.stop();
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── Test 2b: the IO thread sleeps in one wait, sockets or not ──────────────
//
// With a socket on its reactor (a Reach::Network node) the IO thread used to
// sleep on the sockets alone and look at its rings every millisecond.  It
// now sleeps in one wait that a ring writer of another process can end: it
// does not wake while nothing happens, and wakes at once when a ring writer
// wakes it, or a datagram comes.

static void testIoThreadOneWait()
{
    std::cout << "[IoThread] one wait for sockets and ring writers ... ";
    int prior = tests_passed;
    using namespace std::chrono;

    comm::transport::IoReactor reactor;
    comm::NodeOptions nopts; // Reach::Machine: its wake channel is reachable from other processes
    comm::IoThread iot(reactor, nopts);

    comm::platform::UdpSocket socket;
    CHECK(socket.bind({comm::platform::Ipv4Address::loopback(), 0}), "a socket to watch");
    socket.setNonBlocking(true);
    std::atomic<int> datagrams{0};
    reactor.addFd(socket.nativeFd(), [&](comm::platform::socket_t, uint8_t) {
        char buf[64];
        comm::platform::Ipv4Endpoint from;
        while (socket.recvFrom(buf, sizeof(buf), from) >= 0)
            datagrams.fetch_add(1);
    });

    std::atomic<int> rounds{0};
    std::atomic<bool> work{false};
    std::atomic<int64_t> seen_at{0};
    auto handle = iot.registerPoller([&] {
        rounds.fetch_add(1);
        if (work.exchange(false))
        {
            seen_at.store(steady_clock::now().time_since_epoch().count());
            return microseconds{0};
        }
        return comm::IoThread::kNoHurry;
    });
    std::this_thread::sleep_for(milliseconds{50}); // settled into its sleep

    const int before = rounds.load();
    std::this_thread::sleep_for(milliseconds{300});
    const int idle_rounds = rounds.load() - before;
    CHECK(idle_rounds <= 10, "idle with a socket: it sleeps (no round every millisecond)");

    if (!iot.wakeName().empty())
    {
        // What a ring writer does after writing: its own flag, a full
        // barrier, then the wake.
        auto sender = comm::transport::ShmWakeSender::open(iot.wakeName());
        CHECK(sender != nullptr, "a ring writer can open the IO thread's wake channel");
        if (sender)
        {
            const auto t0 = steady_clock::now();
            work.store(true);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            sender->wakeIfSleeping();
            while (seen_at.load() == 0 && steady_clock::now() - t0 < seconds{2})
                std::this_thread::sleep_for(microseconds{200});
            const auto took = steady_clock::time_point(steady_clock::duration(seen_at.load())) - t0;
            CHECK(seen_at.load() != 0 && took < milliseconds{50},
                  "a ring writer's wake ends the sleep at once, sockets or not");
        }
    }

    // A datagram ends it too.
    comm::platform::UdpSocket sender_socket;
    const char hello[] = "hi";
    const auto t1 = steady_clock::now();
    sender_socket.sendTo(hello, sizeof(hello), {comm::platform::Ipv4Address::loopback(), socket.localPort()});
    while (datagrams.load() == 0 && steady_clock::now() - t1 < seconds{2})
        std::this_thread::sleep_for(microseconds{200});
    CHECK(datagrams.load() == 1 && steady_clock::now() - t1 < milliseconds{200}, "a datagram is read as it comes");

    iot.unregisterPoller(handle);
    reactor.removeFd(socket.nativeFd());
    iot.settle();
    iot.stop();

    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── Test 3: Unified Node — same-process pub/sub ───────────────────────────

struct SimpleMsg {
    int value;
};

static void testSameProcessPubSub()
{
    std::cout << "[UnifiedNode] Testing same-process pub/sub ... ";
    int prior = tests_passed;

    // Use a dedicated domain so we don't collide with other tests.
    comm::Domain domain(500);

    comm::NodeOptions nopts;
    nopts.reach = lux::communication::Reach::Process; // same-process only

    comm::Node node("test_node", domain, nopts);

    std::atomic<int> received{0};
    int last_value = -1;

    auto pub = node.createPublisher<SimpleMsg>("test/topic");
    auto sub = node.createSubscriber<SimpleMsg>(
        "test/topic",
        [&](const SimpleMsg& msg) {
            last_value = msg.value;
            received.fetch_add(1, std::memory_order_relaxed);
        });

    CHECK(pub != nullptr, "Publisher created");
    CHECK(sub != nullptr, "Subscriber created");

    // Attach executor and spin in background thread (matching existing test pattern).
    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    std::thread spin_th([&] { executor.spin(); });

    // Publish 10 messages.
    constexpr int N = 10;
    for (int i = 0; i < N; ++i) {
        SimpleMsg m{i};
        pub->publish(m);
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (received.load() < N &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    executor.stop();
    spin_th.join();

    CHECK(received.load() == N,
          "Received all messages (got " + std::to_string(received.load()) + "/" + std::to_string(N) + ")");
    CHECK(last_value == N - 1, "Last message correct");

    node.stop();
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── Test 4: Multiple topics / subscribers ──────────────────────────────────

struct TopicA { int a; };
struct TopicB { int id; double value; };

static void testMultipleTopics()
{
    std::cout << "[UnifiedNode] Testing multiple topics ... ";
    int prior = tests_passed;

    comm::Domain domain(501);
    comm::NodeOptions nopts;
    nopts.reach = lux::communication::Reach::Process; // same-process only

    comm::Node node("multi_test", domain, nopts);

    std::atomic<int> countA{0}, countB{0};

    auto pubA = node.createPublisher<TopicA>("topic/a");
    auto pubB = node.createPublisher<TopicB>("topic/b");

    auto subA = node.createSubscriber<TopicA>(
        "topic/a", [&](const TopicA&) { countA++; });
    auto subB = node.createSubscriber<TopicB>(
        "topic/b", [&](const TopicB&) { countB++; });

    // Two subscribers on same topic.
    std::atomic<int> countA2{0};
    auto subA2 = node.createSubscriber<TopicA>(
        "topic/a", [&](const TopicA&) { countA2++; });

    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    std::thread spin_th([&] { executor.spin(); });

    for (int i = 0; i < 5; ++i)
        pubA->publish(TopicA{i});

    for (int i = 0; i < 3; ++i)
        pubB->publish(TopicB{1, 3.14});
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((countA.load() < 5 || countB.load() < 3 || countA2.load() < 5) &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    executor.stop();
    spin_th.join();

    CHECK(countA.load() == 5, "TopicA: 5 msgs received");
    CHECK(countA2.load() == 5, "TopicA subscriber 2: 5 msgs received");
    CHECK(countB.load() == 3, "TopicB: 3 msgs received");

    node.stop();
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── Test 5: Publish with shared_ptr (zero-copy intra) ─────────────────────

/// Non-SmallValueMessage type — uses shared_ptr path, enabling zero-copy pointer test.
struct HeapMsg {
    std::string data;
    int value;
};

static void testZeroCopyPublish()
{
    std::cout << "[UnifiedNode] Testing shared_ptr publish (zero-copy) ... ";
    int prior = tests_passed;

    comm::Domain domain(502);
    comm::NodeOptions nopts;
    nopts.reach = lux::communication::Reach::Process; // same-process only

    comm::Node node("zc_test", domain, nopts);

    const HeapMsg* received_ptr = nullptr;
    std::atomic<bool> got_it{false};

    auto pub = node.createPublisher<HeapMsg>("zc/topic");
    auto sub = node.createSubscriber<HeapMsg>(
        "zc/topic",
        [&](std::shared_ptr<HeapMsg> msg) {
            received_ptr = msg.get();
            got_it.store(true);
        });

    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    std::thread spin_th([&] { executor.spin(); });

    auto msg = std::make_shared<HeapMsg>();
    msg->data = "hello";
    msg->value = 42;
    const HeapMsg* original_ptr = msg.get();
    pub->publish(msg);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!got_it.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    executor.stop();
    spin_th.join();

    CHECK(got_it.load(), "Message received");
    // With single subscriber sharing the same process, the pointer should be identical.
    CHECK(received_ptr == original_ptr, "Zero-copy: same pointer");

    node.stop();
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── Test 6: Node stop() orderly shutdown ───────────────────────────────────

static void testNodeStop()
{
    std::cout << "[UnifiedNode] Testing orderly stop() ... ";
    int prior = tests_passed;

    comm::Domain domain(503);
    comm::NodeOptions nopts;
    nopts.reach = lux::communication::Reach::Process; // same-process only

    {
        comm::Node node("stop_test", domain, nopts);

        auto pub = node.createPublisher<SimpleMsg>("stop/topic");
        auto sub = node.createSubscriber<SimpleMsg>(
            "stop/topic",
            [](const SimpleMsg&) {});

        pub->publish(SimpleMsg{1});

        node.stop();
        // After stop, publishing should still not crash (just no-op or queue silently).
        pub->publish(SimpleMsg{2});
        CHECK(true, "stop() completed without crash");
    }
    // Node destructor runs.
    CHECK(true, "Node destroyed without crash");

    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── Test 7: Emplace publish ────────────────────────────────────────────────

static void testEmplace()
{
    std::cout << "[UnifiedNode] Testing emplace publish ... ";
    int prior = tests_passed;

    comm::Domain domain(504);
    comm::NodeOptions nopts;
    nopts.reach = lux::communication::Reach::Process; // same-process only

    comm::Node node("emplace_test", domain, nopts);

    std::atomic<int> received{0};
    int got_value = -1;

    auto pub = node.createPublisher<SimpleMsg>("emplace/topic");
    auto sub = node.createSubscriber<SimpleMsg>(
        "emplace/topic",
        [&](const SimpleMsg& msg) {
            got_value = msg.value;
            received++;
        });

    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    std::thread spin_th([&] { executor.spin(); });

    pub->emplace(99);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (received.load() < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    executor.stop();
    spin_th.join();

    CHECK(received.load() == 1, "Emplace message received");
    CHECK(got_value == 99, "Emplace message value correct");

    node.stop();
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── main ───────────────────────────────────────────────────────────────────

// ─── Test: loan() when no subscriber is reachable over SHM ──────────────────

static void testLoanSameProcess()
{
    std::cout << "[UnifiedNode] Testing loan() with same-process subscribers only ... ";
    int prior = tests_passed;

    comm::Domain domain(507);
    comm::Node node("loan_node", domain); // default reach; nobody else is in this domain

    std::atomic<int> received{0};
    int last_value = -1;

    auto pub = node.createPublisher<SimpleMsg>("test/loan");
    auto sub = node.createSubscriber<SimpleMsg>(
        "test/loan",
        [&](const SimpleMsg& msg) {
            last_value = msg.value;
            received.fetch_add(1, std::memory_order_relaxed);
        });

    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    std::thread spin_th([&] { executor.spin(); });

    // A loan is how the caller fills a message in place; whether anyone is
    // listening over SHM is not the caller's business.
    constexpr int N = 10;
    int usable_loans = 0;
    for (int i = 0; i < N; ++i) {
        auto loan = pub->loan();
        if (!loan)
            continue;
        ++usable_loans;
        loan->value = i;
        pub->publish(std::move(loan));
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (received.load() < N &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    executor.stop();
    spin_th.join();

    CHECK(usable_loans == N,
          "loan() always yields a message to fill (got " + std::to_string(usable_loans) + "/" + std::to_string(N) + ")");
    CHECK(received.load() == N,
          "Loaned messages reach same-process subscribers (got " + std::to_string(received.load()) + "/" + std::to_string(N) + ")");
    CHECK(last_value == N - 1, "Last loaned message correct");

    // A loan can be moved around, and one that is dropped or cancelled
    // publishes nothing.
    {
        auto a = pub->loan();
        a->value = 123;
        auto b = std::move(a);
        CHECK(!a && b && b->value == 123, "A moved loan carries the message; the source is empty");
        b.cancel();
        CHECK(!b, "A cancelled loan is empty");
        pub->publish(std::move(b)); // empty: nothing happens
        auto dropped = pub->loan();
    }

    // Messages too large to be passed by value take the shared_ptr route.
    struct LargePod
    {
        int value;
        char padding[512];
    };
    std::atomic<int> large_received{0};
    int large_value = -1;
    auto large_pub = node.createPublisher<LargePod>("test/loan_large");
    auto large_sub = node.createSubscriber<LargePod>(
        "test/loan_large",
        [&](std::shared_ptr<LargePod> msg) {
            large_value = msg->value;
            large_received.fetch_add(1, std::memory_order_relaxed);
        });
    {
        auto loan = large_pub->loan();
        loan->value = 77;
        large_pub->publish(std::move(loan));
    }
    std::thread spin_again([&] { executor.spin(); });
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (large_received.load() < 1 &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    executor.stop();
    spin_again.join();

    CHECK(received.load() == N, "Cancelled and dropped loans published nothing");
    CHECK(large_received.load() == 1 && large_value == 77, "A large loaned message is delivered");

    node.stop();
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── A topic name too long to announce ───────────────────────────────────────
// Announcements hold 239 characters of a topic name; a longer one used to be
// cut, and then matched nothing on the other side (the full name is compared):
// endpoints on it never connected to other processes, and nobody said so.
// Now they are not announced, and that is reported; in the process they work.

// ─── No copy for nobody ──────────────────────────────────────────────────────
// publish(const T&) copies a large message into a shared_ptr for the
// subscribers in this process — it used to do so with none there too (a
// topic read only by other processes paid a full copy per message).

namespace no_copy_test
{
    std::atomic<int> copies{0};

    struct Counted
    {
        std::vector<int> data = std::vector<int>(64, 7);
        Counted() = default;
        Counted(const Counted& other) : data(other.data) { copies.fetch_add(1); }
        Counted& operator=(const Counted& other)
        {
            data = other.data;
            copies.fetch_add(1);
            return *this;
        }
    };
}

static void testNoCopyForNobody()
{
    std::cout << "[UnifiedNode] a message is copied only for subscribers in this process ... " << std::flush;
    const int prior = tests_passed;
    using no_copy_test::Counted;
    using no_copy_test::copies;

    comm::Domain domain(508);
    comm::Node node("no_copy", domain, comm::NodeOptions{.reach = comm::Reach::Process});
    auto pub = node.createPublisher<Counted>("no_copy/topic");

    const Counted msg;
    copies = 0;
    pub->publish(msg);
    CHECK(copies.load() == 0, "nobody listens: publish(const T&) makes no copy");

    std::atomic<int> got{0};
    auto sub = node.createSubscriber<Counted>("no_copy/topic", [&](const Counted&) { got.fetch_add(1); });
    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    copies = 0;
    pub->publish(msg);
    executor.spinSome();
    CHECK(copies.load() == 1 && got.load() == 1, "one subscriber: one copy");

    executor.removeNode(node);
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

static void testLongTopicName()
{
    std::cout << "[UnifiedNode] a topic name too long to announce ... " << std::flush;
    const int prior = tests_passed;
    CollectReports reports;
    comm::Domain domain(507);
    comm::Node node("long_names", domain);
    const std::string topic = "long/" + std::string(300, 'x');

    std::atomic<int> received{0};
    auto pub = node.createPublisher<SimpleMsg>(topic);
    auto sub = node.createSubscriber<SimpleMsg>(topic, [&](const SimpleMsg&) { received.fetch_add(1); });
    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    std::thread spin_th([&] { executor.spin(); });
    pub->publish(SimpleMsg{1});
    for (int i = 0; i < 200 && received.load() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    executor.stop();
    spin_th.join();
    CHECK(received.load() == 1, "the long-named topic works within the process");

    int too_long = 0;
    for (const auto& r : reports.take())
        if (r.code == comm::DiagnosticCode::TopicNameTooLong && r.topic == topic)
            ++too_long;
    // A node limited to its process (no shared memory, as on Android) announces
    // nothing, so it has nothing to report.
    CHECK(too_long == (node.reach() == comm::Reach::Process ? 0 : 2),
          "both endpoints report that the name is too long to announce");
    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── FramePool: the bytes of messages from other processes ──────────────────
// One thread takes frames (the IO thread), others give them back after
// reading them (executor threads).  A frame comes back for reuse, holds what
// it was given, and one too small for a message is replaced.

static bool readInt(void* msg, const void* bytes, size_t size)
{
    if (size != sizeof(int))
        return false;
    std::memcpy(msg, bytes, sizeof(int));
    return true;
}

static void testFramePool()
{
    std::cout << "[FramePool] reuse, sizes, givers on other threads ... " << std::flush;
    const int prior = tests_passed;
    using comm::detail::FrameRef;
    comm::detail::FramePool pool;

    // Given back, taken again: the same frame, holding the new bytes.
    const int a = 41, b = 42;
    FrameRef first = pool.take(&a, sizeof a, &readInt);
    int out = 0;
    CHECK(first && first.readInto(&out) && out == 41, "a frame reads back what it was given");
    first.reset();
    FrameRef second = pool.take(&b, sizeof b, &readInt);
    out = 0;
    CHECK(second.readInto(&out) && out == 42, "a reused frame holds the new bytes");

    // Bytes that are not a message: read() says so.
    const char three[3] = {1, 2, 3};
    FrameRef odd = pool.take(three, sizeof three, &readInt);
    CHECK(!odd.readInto(&out), "bytes that are not the message are refused");
    odd.reset();
    second.reset();

    // A frame too small for the next message makes way for a larger one.
    std::vector<char> big(comm::detail::FramePool::kMaxFrame, 'x');
    big.back() = 'y';
    bool big_ok = false;
    FrameRef large = pool.take(big.data(), big.size(),
                               [](void* msg, const void* bytes, size_t size)
                               {
                                   const auto* c = static_cast<const char*>(bytes);
                                   *static_cast<bool*>(msg) = size == comm::detail::FramePool::kMaxFrame &&
                                                              c[0] == 'x' && c[size - 1] == 'y';
                                   return true;
                               });
    CHECK(large.readInto(&big_ok) && big_ok, "a frame of the largest size holds all of it");
    large.reset();

    // Taken on this thread, given back on four others, many times over.
    constexpr int kRounds = 20000;
    std::atomic<int> read_ok{0};
    std::atomic<int> read_bad{0};
    moodycamel::ConcurrentQueue<FrameRef> handed;
    std::atomic<bool> done{false};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t)
        readers.emplace_back([&]
        {
            FrameRef f;
            for (;;)
            {
                if (handed.try_dequeue(f))
                {
                    int v = -1;
                    (f.readInto(&v) && v >= 0 ? read_ok : read_bad).fetch_add(1);
                    f.reset(); // back to the pool, from this thread
                }
                else if (done.load())
                {
                    if (!handed.try_dequeue(f))
                        break;
                    int v = -1;
                    (f.readInto(&v) && v >= 0 ? read_ok : read_bad).fetch_add(1);
                    f.reset();
                }
            }
        });
    for (int i = 0; i < kRounds; ++i)
        handed.enqueue(pool.take(&i, sizeof i, &readInt));
    done.store(true);
    for (auto& r : readers)
        r.join();
    CHECK(read_ok.load() == kRounds && read_bad.load() == 0, "every frame read on another thread holds its bytes");

    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

// ─── MessageCache: objects large messages are read into, kept ────────────────

static void testMessageCache()
{
    std::cout << "[MessageCache] reuse, the bound, objects outliving the cache's owner ... " << std::flush;
    const int prior = tests_passed;

    struct Large
    {
        std::vector<int> buffer;
        int              tag = 0;
    };
    using Cache = comm::detail::MessageCache<Large>;

    auto cache = std::make_shared<Cache>();
    const Large* first_obj = nullptr;
    const int* first_buffer = nullptr;
    {
        auto m = cache->take();
        m->buffer.assign(1000, 7);
        first_obj = m.get();
        first_buffer = m->buffer.data();
    }
    CHECK(cache->keptCount() == 1, "an object comes back when the last shared_ptr goes");
    {
        auto m = cache->take();
        CHECK(m.get() == first_obj && m->buffer.data() == first_buffer, "and is handed out again, its buffer kept");
        CHECK(cache->keptCount() == 0, "while out, it is not kept");
    }

    // At most kKeep kept, however many were out at once.
    {
        std::vector<std::shared_ptr<Large>> out;
        for (size_t i = 0; i < Cache::kKeep + 4; ++i)
            out.push_back(cache->take());
    }
    CHECK(cache->keptCount() == Cache::kKeep, "at most kKeep are kept");

    // Out on other threads when its owner lets go of the cache: they come
    // back to it all the same, and it goes with the last of them.
    std::weak_ptr<Cache> watch = cache;
    std::vector<std::shared_ptr<Large>> out;
    for (int i = 0; i < 2; ++i)
        out.push_back(cache->take());
    cache.reset();
    CHECK(!watch.expired(), "the cache lives while an object of it is out");
    std::thread([held = std::move(out)]() mutable { held.clear(); }).join();
    CHECK(watch.expired(), "and goes with the last of them");

    std::cout << "OK (" << (tests_passed - prior) << " checks)\n";
}

int main()
{
    std::cout << "=== Phase 5: Unified Transport Test ===\n\n";

    testPeerMatching();
    testTypeIdentity();
    testDiagnostics();
    testIoThread();
    testIoThreadPollersChangingPollers();
    testIoThreadOneWait();
    testSameProcessPubSub();
    testMultipleTopics();
    testZeroCopyPublish();
    testNodeStop();
    testEmplace();
    testLoanSameProcess();
    testFramePool();
    testMessageCache();
    testLongTopicName();
    testNoCopyForNobody();

    std::cout << "\n=== Results: "
              << tests_passed << " passed, "
              << tests_failed << " failed ===\n";

    return tests_failed > 0 ? 1 : 0;
}
