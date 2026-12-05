/**
 * @file discovery_test.cpp
 * @brief Phase 1 Discovery Service integration test.
 *
 * Tests:
 *  1. SharedMemory create / open / read-write / unlink
 *  2. ShmRegistry announce / lookup / withdraw / GC
 *  3. DiscoveryService announce / lookup / events / reactive wait
 */
#include "test_support.hpp"
#include <iostream>
#include <cassert>
#include <cstring>
#include <thread>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <vector>

#include <lux/communication/platform/Process.hpp>
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/detail/Hash.hpp>
#include <lux/communication/discovery/ShmRegistry.hpp>
#include <lux/communication/discovery/DiscoveryService.hpp>
#include <lux/communication/discovery/DiscoveryPacket.hpp>
#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/NodeOptions.hpp>
#include <algorithm>

namespace platform  = lux::communication::platform;
namespace discovery = lux::communication::discovery;

// ─── Test 1: SharedMemory ──────────────────────────────────────────────────────

static void testSharedMemory()
{
    std::cout << "[SharedMemory] Testing create / write / re-open / read ... ";

    const std::string name = "lux_test_shm_42";
    constexpr size_t  size = 4096;

    // Clean up any stale segment from a prior run
    {
        auto seg = platform::SharedMemorySegment::open(name, size, false);
        if (seg) { seg->unlink(); seg.reset(); }
    }

    // Create
    auto seg1 = platform::SharedMemorySegment::open(name, size, true);
    assert(seg1 && "Failed to create shared memory segment");
    assert(seg1->wasCreated());
    assert(seg1->data());
    assert(seg1->size() == size);

    // Write a pattern
    std::memset(seg1->data(), 0xAB, size);

    // Open existing (not create)
    auto seg2 = platform::SharedMemorySegment::open(name, size, false);
    assert(seg2 && "Failed to open existing shared memory segment");
    assert(!seg2->wasCreated());

    // Verify pattern
    auto* bytes = static_cast<const uint8_t*>(seg2->data());
    for (size_t i = 0; i < size; ++i) {
        assert(bytes[i] == 0xAB);
    }

    // Clean up
    seg1->unlink();
    seg2.reset();
    seg1.reset();

    std::cout << "OK\n";
}

// ─── Test 2: PlatformDefs ──────────────────────────────────────────────────────

static void testPlatformDefs()
{
    std::cout << "[PlatformDefs] pid / hostname / time ... ";

    uint32_t pid = platform::currentPid();
    assert(pid != 0);

    std::string hostname = platform::currentHostname();
    assert(!hostname.empty());
    assert(hostname != "unknown");

    uint64_t t1 = platform::steadyNowNs();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    uint64_t t2 = platform::steadyNowNs();
    assert(t2 > t1);

    // The clock must not wrap: 5 ms of sleep is 5 ms, give or take scheduling.
    if (t2 <= t1 || t2 - t1 > 5'000'000'000ull)
    {
        std::cerr << "\n  FAIL: steadyNowNs went from " << t1 << " to " << t2 << "\n";
        std::abort();
    }
    if (!platform::processAlive(pid))
    {
        std::cerr << "\n  FAIL: processAlive() says this process does not exist\n";
        std::abort();
    }

    // A process is its ID and its start: the same ID with another start is
    // a process that ended before ours got the number.
    const platform::ProcessId self = platform::currentProcess();
    if (self.pid != pid || self.start == 0 || !platform::processAlive(self) ||
        platform::processAlive(platform::ProcessId{pid, self.start + 1}))
    {
        std::cerr << "\n  FAIL: currentProcess() / processAlive(ProcessId): pid=" << self.pid
                  << " start=" << self.start << "\n";
        std::abort();
    }

    std::cout << "pid=" << pid << " host=" << hostname
              << " dt=" << (t2 - t1) / 1000000 << "ms ... OK\n";
}

// ─── Helpers ──────────────────────────────────────────────────────────────────

/// assert() that also fires in Release builds.
static void require(bool cond, const char* msg)
{
    if (!cond) {
        std::cerr << "\n  FAIL: " << msg << "\n";
        std::abort();
    }
}

/// Remove a registry segment left behind by an earlier (crashed) run.
static void removeStaleRegistry(size_t domain_id)
{
    auto seg = platform::SharedMemorySegment::open(
        discovery::ShmRegistry::segmentName(domain_id), 4096, false);
    if (seg) { seg->unlink(); seg.reset(); }
}

/// A PID no process on this machine has.
static uint32_t deadPid()
{
    uint32_t pid = 0x7FFFFF00u; // far above what either OS hands out; checked anyway
    while (platform::processAlive(pid))
        pid -= 4;
    return pid;
}

/// An endpoint as another process on @p machine would register it.
static discovery::TopicEndpoint foreignEndpoint(discovery::MachineId machine, size_t domain_id,
                                                const char* topic, discovery::Role role)
{
    discovery::TopicEndpoint ep;
    ep.topic_name = topic;
    ep.type_name  = "TestMsg";
    ep.type_hash  = 12345;
    ep.role       = role;
    ep.domain_id  = domain_id;
    ep.id         = {machine, {platform::currentPid() + 12345, 0}, 1};
    ep.hostname   = platform::currentHostname();
    return ep;
}

// ─── Test 3: fnv1a hash ────────────────────────────────────────────────────────

static void testHash()
{
    std::cout << "[Hash] fnv1a_64 ... ";

    uint64_t h1 = lux::communication::detail::fnv1a_64("hello", 5);
    uint64_t h2 = lux::communication::detail::fnv1a_64(std::string("hello"));
    require(h1 == h2, "same bytes hash equally");
    require(h1 != lux::communication::detail::fnv1a_64("world", 5), "different bytes hash differently");

    std::cout << "OK\n";
}

// ─── Test 4: ShmRegistry ──────────────────────────────────────────────────────

static void testShmRegistry()
{
    std::cout << "[ShmRegistry] announce / lookup / snapshot / touch / withdraw / GC ... ";

    constexpr size_t domain_id = 99999;
    removeStaleRegistry(domain_id);

    auto registry = expectOk(discovery::ShmRegistry::open(domain_id, 64));

    auto pub = foreignEndpoint(registry.machine(), domain_id, "/test/topic", discovery::Role::Publisher);
    pub.net_port = 9000;

    int32_t slot = registry.announce(pub);
    require(slot >= 0, "announce returns a slot");
    const uint64_t gen = registry.generation();
    require(gen > 0, "announce bumps the generation");

    // lookup returns exactly what was announced.
    auto found = registry.lookup("/test/topic", discovery::Role::Publisher);
    require(found.size() == 1, "lookup finds the publisher");
    require(found[0] == pub, "lookup round-trips every field");
    require(registry.lookup("/test/topic", discovery::Role::Subscriber).empty(),
            "lookup filters by role");
    require(registry.lookup("/other/topic", discovery::Role::Publisher).empty(),
            "lookup filters by topic");
    require(registry.lookup("/test/topic", discovery::Role::Publisher, 999).empty(),
            "lookup filters by type hash");

    // snapshot is keyed by slot and carries the revision.
    auto snap = registry.snapshot();
    require(snap.size() == 1 && snap.count(slot) == 1, "snapshot has the slot");
    require(snap[slot].endpoint == pub, "snapshot round-trips every field");
    require(snap[slot].revision == 0, "new entries start at revision 0");

    // touch bumps the revision and the generation, not the record.
    require(registry.touch(slot, pub), "the owner can touch its entry");
    snap = registry.snapshot();
    require(snap[slot].revision == 1, "touch bumps the revision");
    require(snap[slot].endpoint == pub, "touch leaves the record alone");
    require(registry.generation() > gen, "touch bumps the generation");

    // A slot index is not ownership: the slot may have been reclaimed and
    // reused, so every call names the endpoint and leaves a stranger's entry alone.
    auto stranger = pub;
    stranger.id.index = pub.id.index + 1;
    require(!registry.touch(slot, stranger) && !registry.heartbeat(slot, stranger) &&
                !registry.withdraw(slot, stranger),
            "an endpoint cannot act on a slot it does not own");
    require(registry.snapshot()[slot].revision == 1, "the entry was left alone");
    require(registry.heartbeat(slot, pub), "the owner's heartbeat is accepted");

    // withdraw
    require(registry.withdraw(slot, pub), "the owner can withdraw its entry");
    require(!registry.heartbeat(slot, pub), "heartbeat reports that the registration is gone");
    require(registry.lookup("/test/topic", discovery::Role::Publisher).empty(),
            "withdrawn entries are gone");
    require(registry.snapshot().empty(), "snapshot is empty after withdraw");

    // GC.  Quiet and its process gone: the owner crashed, the entry goes.
    using std::chrono::seconds;
    auto crashed = foreignEndpoint(registry.machine(), domain_id, "/gc/topic", discovery::Role::Subscriber);
    crashed.id.process = {deadPid(), 0};
    require(registry.announce(crashed) >= 0, "announce for a dead process");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(registry.gcStaleEntries(seconds{0}) == 1, "entries of a dead process are collected");
    require(registry.snapshot().empty(), "collected entries are gone");

    // Quiet but its process exists: it may just be stopped in a debugger, so
    // the entry stays ...
    auto paused = foreignEndpoint(registry.machine(), domain_id, "/gc/topic", discovery::Role::Subscriber);
    paused.id.process = platform::currentProcess();
    slot = registry.announce(paused);
    require(slot >= 0, "announce for a live process");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(registry.gcStaleEntries(seconds{0}) == 0, "a quiet entry of a live process is kept");
    require(registry.snapshot().count(slot) == 1, "it is still registered");

    // ... until it has been quiet for so long that the PID proves nothing.
    require(registry.gcStaleEntries(seconds{0}, seconds{0}) == 1, "abandoned entries are collected");
    require(!registry.heartbeat(slot, paused), "the owner can tell it was collected");
    require(registry.snapshot().empty(), "nothing is left");

    // Quiet, and its PID now belongs to another process (this one, which
    // started at another time): the owner ended, the entry goes.
    if (platform::currentProcess().start != 0)
    {
        auto recycled = foreignEndpoint(registry.machine(), domain_id, "/gc/topic", discovery::Role::Subscriber);
        recycled.id.process = {platform::currentPid(), platform::currentProcess().start + 1};
        require(registry.announce(recycled) >= 0, "announce for a process whose PID was reused");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        require(registry.gcStaleEntries(seconds{0}) == 1, "entries of a reused PID are collected");
        require(registry.snapshot().empty(), "nothing is left after PID reuse");
    }

    removeStaleRegistry(domain_id);
    std::cout << "OK\n";
}

// ─── Test 5: DiscoveryService ─────────────────────────────────────────────────

static void testDiscoveryService()
{
    std::cout << "[DiscoveryService] announce / lookup / withdraw ... ";

    constexpr size_t domain_id = 88888;
    removeStaleRegistry(domain_id);

    auto& svc = *expectOk(discovery::DiscoveryService::getInstance(domain_id));
    svc.start();

    const auto pub = svc.announce({.topic_name = "/ds/topic", .type_name = "DsMsg",
                                   .type_hash = 67890, .role = discovery::Role::Publisher});
    const auto sub = svc.announce({.topic_name = "/ds/topic", .type_name = "DsMsg",
                                   .type_hash = 67890, .role = discovery::Role::Subscriber});
    require(pub.index > 0 && sub.index > 0 && pub != sub, "announce returns distinct ids");
    require(pub.sameProcess(sub), "both are this process's");
    require(pub.tag() != sub.tag(), "their tags differ");

    // The service fills in where the endpoint lives.
    auto registry = expectOk(discovery::ShmRegistry::open(domain_id));
    require(registry.machine() == svc.machine() && svc.machine().value != 0,
            "the service is on the registry's machine");
    auto raw = registry.lookup("/ds/topic", discovery::Role::Publisher);
    require(raw.size() == 1, "announced endpoint is in the registry");
    require(raw[0].id.process == platform::currentProcess(), "process filled in");
    require(raw[0].id.machine == svc.machine(), "machine filled in");
    require(raw[0].hostname == platform::currentHostname(), "hostname filled in");
    require(raw[0].domain_id == domain_id, "domain filled in");
    require(raw[0].id == pub, "the endpoint carries the id announce() returned");
    require(raw[0].type_hash == 67890 && raw[0].type_name == "DsMsg", "type kept");

    // lookup never returns endpoints of the calling process.
    require(svc.lookup("/ds/topic", discovery::Role::Publisher).empty(),
            "lookup excludes our own endpoints");

    svc.withdraw(pub);
    require(registry.lookup("/ds/topic", discovery::Role::Publisher).empty(),
            "withdraw removes the endpoint");
    svc.withdraw(sub);
    svc.withdraw(sub); // unknown handle: no-op

    svc.stop();
    removeStaleRegistry(domain_id);
    std::cout << "OK\n";
}

// ─── Test 6: same-machine discovery events without network ────────────────────
//
// A peer process on this machine is simulated by writing an entry with a
// foreign PID straight into the SHM registry.  The DiscoveryService must report
// it (and its update / withdrawal) purely from the registry — multicast stays off.

static void testLocalDiscoveryWithoutNetwork()
{
    std::cout << "[DiscoveryService] SHM-only discovery events (network off) ... ";

    constexpr size_t domain_id = 77777;
    removeStaleRegistry(domain_id);

    auto& svc = *expectOk(discovery::DiscoveryService::getInstance(domain_id));
    svc.start();
    require(!svc.networkEnabled(), "network must be off unless enableNetwork() is called");

    using Type = discovery::DiscoveryEventType;
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<discovery::DiscoveryEvent> events;
    uint64_t listener = svc.addListener("/local/topic",
        [&](const discovery::DiscoveryEvent& ev) {
            std::lock_guard<std::mutex> lk(mtx);
            events.push_back(ev);
            cv.notify_all();
        });

    // Wait for the next event and check it is the expected one.
    size_t seen = 0;
    auto expectEvent = [&](Type type, const discovery::TopicEndpoint& ep, const char* what) {
        std::unique_lock<std::mutex> lk(mtx);
        require(cv.wait_for(lk, std::chrono::seconds(2), [&] { return events.size() > seen; }), what);
        require(events[seen].type == type, what);
        require(events[seen].endpoint == ep, what);
        ++seen;
    };

    // Simulated peer process.
    auto peer = expectOk(discovery::ShmRegistry::open(domain_id));
    const auto pub = foreignEndpoint(peer.machine(), domain_id, "/local/topic", discovery::Role::Publisher);

    int32_t slot = peer.announce(pub);
    require(slot >= 0, "peer announce");
    expectEvent(Type::EndpointDiscovered, pub, "announce -> EndpointDiscovered");
    require(svc.lookup("/local/topic", discovery::Role::Publisher).size() == 1,
            "lookup sees the peer");

    // An endpoint on another topic is not reported to this listener.
    const auto other_pub = foreignEndpoint(peer.machine(), domain_id, "/other/topic", discovery::Role::Publisher);
    int32_t other = peer.announce(other_pub);

    peer.touch(slot, pub);
    expectEvent(Type::EndpointUpdated, pub, "touch -> EndpointUpdated");

    peer.withdraw(slot, pub);
    expectEvent(Type::EndpointLost, pub, "withdraw -> EndpointLost");

    peer.withdraw(other, other_pub);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
        std::lock_guard<std::mutex> lk(mtx);
        require(events.size() == seen, "no events for other topics");
    }

    svc.removeListener(listener);
    svc.stop();
    removeStaleRegistry(domain_id);
    std::cout << "OK\n";
}

// ─── Test 7: waitForChange is woken by writers, not polled ────────────────────

static void testRegistryWaitIsReactive()
{
    std::cout << "[ShmRegistry] waitForChange wake-up / timeout ... ";

    constexpr size_t domain_id = 66666;
    removeStaleRegistry(domain_id);

    auto waiter_side = expectOk(discovery::ShmRegistry::open(domain_id, 64));
    auto writer_side = expectOk(discovery::ShmRegistry::open(domain_id, 64)); // separate mapping, like another process

    using clock = std::chrono::steady_clock;
    auto ms_since = [](clock::time_point t0) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
    };

    // Nothing changes → times out and reports "no change".
    {
        auto t0 = clock::now();
        bool changed = waiter_side.waitForChange(waiter_side.generation(),
                                                 std::chrono::milliseconds(100));
        require(!changed, "waitForChange must time out when nothing changes");
        require(ms_since(t0) >= 90, "waitForChange returned before its timeout");
    }

    // Several waiters blocked with a long timeout are all woken by one write.
    auto expectWake = [&](const char* what, auto&& mutate) {
        constexpr int kWaiters = 3;
        const uint64_t gen = waiter_side.generation();
        std::atomic<int> waiting{0}, woken{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < kWaiters; ++i) {
            threads.emplace_back([&] {
                waiting.fetch_add(1);
                if (waiter_side.waitForChange(gen, std::chrono::seconds(10)))
                    woken.fetch_add(1);
            });
        }
        while (waiting.load() < kWaiters) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(50)); // let them block

        auto t0 = clock::now();
        mutate();
        for (auto& t : threads) t.join();
        auto took = ms_since(t0);

        require(woken.load() == kWaiters, what);
        require(took < 2000, "waiters were not woken promptly (fell back to the timeout?)");
    };

    const auto ep = foreignEndpoint(writer_side.machine(), domain_id, "/wait/topic", discovery::Role::Publisher);
    int32_t slot = -1;
    expectWake("announce must wake all waiters", [&] { slot = writer_side.announce(ep); });
    expectWake("touch must wake all waiters", [&] { writer_side.touch(slot, ep); });
    expectWake("withdraw must wake all waiters", [&] { writer_side.withdraw(slot, ep); });
    expectWake("wakeWaiters must wake all waiters", [&] { writer_side.wakeWaiters(); });

    // A change that already happened is reported without blocking.
    {
        const uint64_t stale = waiter_side.generation() - 1;
        auto t0 = clock::now();
        require(waiter_side.waitForChange(stale, std::chrono::seconds(10)),
                "stale generation must report a change");
        require(ms_since(t0) < 1000, "stale generation must not block");
    }

    removeStaleRegistry(domain_id);
    std::cout << "OK\n";
}

// ─── main ─────────────────────────────────────────────────────────────────────

// ─── The registry's name lives as long as somebody has it open ─────────────────

static void testRegistryNameGoesWithItsLastUser()
{
    std::cout << "[registry] the last one out removes the name ... " << std::flush;
    constexpr size_t kDomain = 7717;
    removeStaleRegistry(kDomain);
    const std::string name = discovery::ShmRegistry::segmentName(kDomain);

    auto exists = [&] {
        std::unique_ptr<platform::SharedMemorySegment> seg(
            platform::SharedMemorySegment::open(name, 4096, /*create=*/false));
        return seg != nullptr;
    };

    {
        auto first = discovery::ShmRegistry::open(kDomain);
        require(first.has_value(), "the registry can be created");
        require(exists(), "and is there under its name");
        {
            auto second = discovery::ShmRegistry::open(kDomain);
            require(second.has_value(), "a second user joins it");

            // Everybody in a domain must agree on the registry's size.
            auto other_size = discovery::ShmRegistry::open(kDomain, 8);
            require(!other_size.has_value() && other_size.error() == lux::communication::ShmError::InvalidHeader,
                    "a user that expects another capacity is refused");
        }
        require(exists(), "one of two leaving does not take the name away");

        // What the first user wrote is what a later one finds.
        auto ep = foreignEndpoint(first->machine(), kDomain, "/registry/kept", discovery::Role::Publisher);
        const int32_t slot = first->announce(ep);
        require(slot >= 0, "announce() finds a slot");
        auto again = discovery::ShmRegistry::open(kDomain);
        require(again.has_value() && again->lookup("/registry/kept", discovery::Role::Publisher).size() == 1,
                "a user that joins later sees what is registered");
    }
    require(!exists(), "the last one out removes the name");

    // The next user starts from nothing rather than from what was left.
    auto fresh = discovery::ShmRegistry::open(kDomain);
    require(fresh.has_value() && fresh->lookup("/registry/kept", discovery::Role::Publisher).empty(),
            "a registry made afterwards is a new one");

    std::cout << "OK\n";
}

// ─── Listeners and their callbacks ─────────────────────────────────────────────
// Callbacks used to run with the listener list locked: a callback that added
// or removed a listener deadlocked, and a slow one held up addListener() —
// creating an endpoint — on every other thread.  removeListener() must still
// return only once the listener's callback is not running.

static void testListenerCallbacks()
{
    std::cout << "[DiscoveryService] listeners from callbacks; a slow callback ... " << std::flush;
    using Type = discovery::DiscoveryEventType;
    using std::chrono::milliseconds;
    constexpr size_t domain_id = 77779;
    removeStaleRegistry(domain_id);
    auto& svc = *expectOk(discovery::DiscoveryService::getInstance(domain_id));
    svc.start();
    auto peer = expectOk(discovery::ShmRegistry::open(domain_id));

    // A deadlock leaves the discovery thread stuck, and stop() with it.
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 150 && !finished.load(); ++i)
            std::this_thread::sleep_for(milliseconds{100});
        if (!finished.load()) {
            std::cerr << "\n  FAIL: deadlocked (a callback that adds or removes a listener)\n";
            std::_Exit(1);
        }
    });
    auto waitFor = [](const std::atomic<bool>& flag) {
        for (int i = 0; i < 300 && !flag.load(); ++i)
            std::this_thread::sleep_for(milliseconds{10});
        return flag.load();
    };
    auto now = [] { return std::chrono::steady_clock::now(); };

    // 1. A slow callback: another thread's addListener() does not wait for
    //    it; removeListener() of that listener does.
    std::atomic<bool> in_slow{false}, slow_done{false};
    const uint64_t slow = svc.addListener("/slow/topic", [&](const discovery::DiscoveryEvent& ev) {
        if (ev.type != Type::EndpointDiscovered || in_slow.load())
            return;
        in_slow = true;
        std::this_thread::sleep_for(milliseconds{400});
        slow_done = true;
    });
    auto ep_slow = foreignEndpoint(peer.machine(), domain_id, "/slow/topic", discovery::Role::Publisher);
    ep_slow.id.index = 2;
    const int32_t slot_slow = peer.announce(ep_slow);
    require(slot_slow >= 0 && waitFor(in_slow), "the slow callback was called");
    const auto t0 = now();
    const uint64_t unrelated = svc.addListener("/unrelated", [](const discovery::DiscoveryEvent&) {});
    const auto add_ms = std::chrono::duration_cast<milliseconds>(now() - t0).count();
    require(add_ms < 100, "addListener() waited for a slow callback of another listener");
    svc.removeListener(slow);
    require(slow_done.load(), "removeListener() returned while its callback was still running");

    // 2. From a callback: add a listener, and remove another one.
    std::atomic<int> victim_calls{0};
    const uint64_t victim = svc.addListener("/cb/topic", [&](const discovery::DiscoveryEvent&) { ++victim_calls; });
    std::atomic<uint64_t> added{0};
    std::atomic<bool> done{false};
    const uint64_t self = svc.addListener("/cb/topic", [&](const discovery::DiscoveryEvent& ev) {
        if (ev.type != Type::EndpointDiscovered || done.load())
            return;
        added = svc.addListener("/cb/other", [](const discovery::DiscoveryEvent&) {});
        svc.removeListener(victim);
        done = true;
    });
    const auto ep_cb = foreignEndpoint(peer.machine(), domain_id, "/cb/topic", discovery::Role::Publisher);
    const int32_t slot_cb = peer.announce(ep_cb);
    require(slot_cb >= 0 && waitFor(done), "the callback added and removed listeners");
    const int calls_then = victim_calls.load();
    peer.touch(slot_cb, ep_cb); // an update: the removed listener hears nothing of it
    std::this_thread::sleep_for(milliseconds{300});
    require(victim_calls.load() == calls_then, "a listener removed from a callback was still called");

    svc.removeListener(self);
    svc.removeListener(added.load());
    svc.removeListener(unrelated);
    peer.withdraw(slot_cb, ep_cb);
    peer.withdraw(slot_slow, ep_slow);
    finished = true;
    watchdog.join();
    svc.stop();
    removeStaleRegistry(domain_id);
    std::cout << "OK (addListener beside a slow callback: " << add_ms << " ms)\n";
}

// ─── A withdrawn endpoint stays withdrawn ──────────────────────────────────────
// A heartbeat or a repeated announcement of an endpoint can reach a peer after
// the endpoint's withdrawal: the sender sent it a moment before (it used to
// copy its endpoints and send outside the lock withdraw() took), or the network
// reordered the two.  The peer must not take the endpoint back.

static void testWithdrawnStaysWithdrawn()
{
    std::cout << "[DiscoveryService] a heartbeat after the withdrawal does not bring an endpoint back ... "
              << std::flush;
    using Type = discovery::DiscoveryEventType;
    constexpr size_t domain_id = 77781;
    removeStaleRegistry(domain_id);

    lux::communication::NodeOptions::Network net = lux::communication::NodeOptions::Network::loopbackForTesting();
    net.discovery_port = 30781; // this test's alone
    auto& svc = *expectOk(discovery::DiscoveryService::getInstance(domain_id));
    svc.enableNetwork(net);
    svc.start();

    std::mutex mtx;
    std::vector<discovery::DiscoveryEvent> events;
    const uint64_t listener = svc.addListener("/wd/topic", [&](const discovery::DiscoveryEvent& ev) {
        std::lock_guard<std::mutex> lk(mtx);
        events.push_back(ev);
    });
    auto count = [&](Type type, uint32_t index) {
        std::lock_guard<std::mutex> lk(mtx);
        return std::count_if(events.begin(), events.end(), [&](const discovery::DiscoveryEvent& ev) {
            return ev.type == type && ev.endpoint.id.index == index;
        });
    };

    // Another machine, played by hand.  Straight to the port rather than to
    // the group: Windows does not deliver multicast on loopback.
    platform::UdpSocket other_socket;
    require(other_socket.bind({platform::Ipv4Address::loopback(), 0}), "a socket to send from");
    struct
    {
        platform::UdpSocket& s;
        uint16_t port;
        void send(const discovery::DiscoveryPacket& p) { s.sendTo(&p, sizeof p, {platform::Ipv4Address::loopback(), port}); }
    } other{other_socket, net.discovery_port};
    auto packet = [&](discovery::PacketType type, uint32_t index) {
        discovery::DiscoveryPacket pkt{};
        pkt.type = static_cast<uint8_t>(type);
        pkt.role = static_cast<uint8_t>(discovery::Role::Publisher);
        pkt.domain_id = domain_id;
        pkt.type_hash = 4242;
        pkt.machine_id = 0x0DDBA11;
        pkt.pid = 4321;
        pkt.process_start = 1;
        pkt.endpoint_index = index;
        std::strncpy(pkt.topic_name, "/wd/topic", sizeof(pkt.topic_name) - 1);
        std::strncpy(pkt.hostname, "elsewhere", sizeof(pkt.hostname) - 1);
        return pkt;
    };

    // Datagrams: the first may come before the service listens.  Sent again
    // until heard, as a real peer's repeats would be.
    auto sendUntil = [&](discovery::PacketType type, uint32_t index, Type event) {
        for (int i = 0; i < 40; ++i) {
            other.send(packet(type, index));
            for (int j = 0; j < 5 && count(event, index) == 0; ++j)
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            if (count(event, index) > 0)
                return true;
        }
        return false;
    };
    require(sendUntil(discovery::PacketType::Announce, 1, Type::EndpointDiscovered),
            "an announcement from another machine is heard");
    require(sendUntil(discovery::PacketType::Withdraw, 1, Type::EndpointLost), "its withdrawal is heard");
    other.send(packet(discovery::PacketType::Heartbeat, 1));
    other.send(packet(discovery::PacketType::Announce, 1));
    // Another endpoint of that machine, after: everything before it has been handled.
    require(sendUntil(discovery::PacketType::Heartbeat, 2, Type::EndpointDiscovered), "another endpoint is still heard");
    require(count(Type::EndpointDiscovered, 1) == 1,
            "a heartbeat or announcement after the withdrawal brought the endpoint back");

    svc.removeListener(listener);
    svc.stop();
    removeStaleRegistry(domain_id);
    std::cout << "OK\n";
}

int main()
{
    std::cout << "=== Discovery Phase 1 Tests ===\n";

    testPlatformDefs();
    testHash();
    testSharedMemory();
    testShmRegistry();
    testDiscoveryService();
    testLocalDiscoveryWithoutNetwork();
    testRegistryWaitIsReactive();
    testRegistryNameGoesWithItsLastUser();
    testListenerCallbacks();
    testWithdrawnStaysWithdrawn();

    std::cout << "\nAll tests passed!\n";
    return 0;
}
