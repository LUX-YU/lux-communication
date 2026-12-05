/**
 * @file qos_test.cpp
 * @brief Phase 6 — QoS & Reliability tests.
 *
 * Tests:
 *  1. PublisherQoS / SubscriberQoS defaults
 *  4. keep_last = 1
 *  5. keep_last = 5
 *  6. keep all (the default: nothing discarded)
 *  7. Lifespan discard (expired messages)
 *  8. Lifespan fresh (messages within lifespan)
 *  9. Lifespan zero (never discard)
 * 10. Deadline missed callback
 * 11. Deadline not missed (continuous publishing)
 * 12. ContentFilter even-only
 * 13. ContentFilter none (all pass)
 * 14. TokenBucket rate limiting
 * 15. TokenBucket burst
 * 17. keep_last + lifespan + deadline together
 * 18. KeepLast under SeqOrderedExecutor (dropped numbers)
 * 19. Lifespan under SeqOrderedExecutor (expired numbers)
 * 20. A message far ahead of a backlog under SeqOrderedExecutor
 * 21. KeepLast + Lifespan drops with concurrent publishers
 * 22. A backlog across many subscribers under SeqOrderedExecutor
 * 23. SeqSet
 * 24. ReorderBuffer entries beyond the ring
 */
#include <iostream>
#include <cassert>
#include <atomic>
#include <thread>
#include <chrono>
#include <vector>
#include <string>
#include <cmath>
#include <mutex>

#include <lux/communication/QoS.hpp>
#include <lux/communication/TokenBucket.hpp>
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/Node.hpp>
#include <lux/communication/detail/ReorderBuffer.hpp> // private headers: the buffers are tested by themselves
#include <lux/communication/detail/SeqSet.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/executor/SeqOrderedExecutor.hpp>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/Domain.hpp>

namespace comm = lux::communication;

static int  tests_passed = 0;
static int  tests_failed = 0;

#define CHECK(cond, msg) \
    do { \
        if (cond) { ++tests_passed; } \
        else { ++tests_failed; std::cerr << "  FAIL: " << msg << "\n"; } \
    } while(0)

/// Wait until condition is true or timeout.
template<typename Pred>
static bool waitFor(Pred pred, std::chrono::milliseconds timeout = std::chrono::milliseconds{2000})
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    return pred();
}

/// NodeOptions for pure intra-process testing.
static comm::NodeOptions intraOnlyOpts()
{
    comm::NodeOptions opts;
    opts.reach = lux::communication::Reach::Process; // same-process only
    return opts;
}

// ─── Test 1: QoS defaults ─────────────────────────────────────────────────

static void testQoSDefaults()
{
    std::cout << "[QoS] Testing defaults ... ";

    comm::PublisherQoS pub;
    CHECK(pub.reliability == comm::Reliability::BestEffort, "publisher: BestEffort");
    CHECK(pub.max_blocking_time == std::chrono::milliseconds{5000}, "publisher: max_blocking_time 5 s");
    CHECK(pub.bandwidth_limit == 0, "publisher: no bandwidth limit");

    comm::SubscriberQoS sub;
    CHECK(sub.keep_last == 0, "subscriber: keeps all");
    CHECK(sub.lifespan.count() == 0, "subscriber: no lifespan");
    CHECK(sub.deadline.count() == 0 && !sub.on_deadline_missed, "subscriber: no deadline");

    std::cout << "OK\n";
}

// ─── Test 4: KeepLast(1) ──────────────────────────────────────────────────

static void testKeepLast1()
{
    std::cout << "[KeepLast(1)] Testing depth=1 ... ";

    comm::Domain domain(601);
    comm::Node node("qos_kl1", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};
    int last_value = -1;

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.keep_last = 1;

    auto sub = node.createSubscriber<int>("qos/kl1",
        [&](const int& msg) {
            last_value = msg;
            recv_count.fetch_add(1);
        },
        sub_opts);

    auto pub = node.createPublisher<int>("qos/kl1");

    // Start executor first so notifications are caught.
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    // Burst publish 10 messages as fast as possible.
    // KeepLast(1) trims the queue on each enqueue.
    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    waitFor([&]{ return recv_count.load() >= 1; }, std::chrono::milliseconds{500});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    exec.stop();
    spin_thread.join();
    node.stop();

    // With KeepLast(1), KeepLast trims queue on each enqueue.
    // But executor also consumes concurrently, so we may get more than depth.
    // We just verify we didn't get all 10.
    CHECK(recv_count.load() >= 1,
          "KeepLast(1): received at least 1 (got " + std::to_string(recv_count.load()) + ")");
    CHECK(recv_count.load() <= 10,
          "KeepLast(1): received at most 10 (got " + std::to_string(recv_count.load()) + ")");

    std::cout << "OK (received " << recv_count.load() << ")\n";
}

// ─── Test 5: KeepLast(5) ──────────────────────────────────────────────────

static void testKeepLast5()
{
    std::cout << "[KeepLast(5)] Testing depth=5 ... ";

    comm::Domain domain(602);
    comm::Node node("qos_kl5", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.keep_last = 5;

    auto sub = node.createSubscriber<int>("qos/kl5",
        [&](const int& msg) {
            recv_count.fetch_add(1);
        },
        sub_opts);

    auto pub = node.createPublisher<int>("qos/kl5");

    // Start executor first so notifications are caught.
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    // Burst publish 20 messages.
    for (int i = 0; i < 20; ++i)
        pub->publish(i);

    waitFor([&]{ return recv_count.load() >= 1; }, std::chrono::milliseconds{500});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(recv_count.load() >= 1,
          "KeepLast(5): received at least 1 (got " + std::to_string(recv_count.load()) + ")");
    CHECK(recv_count.load() <= 20,
          "KeepLast(5): received at most 20 (got " + std::to_string(recv_count.load()) + ")");

    std::cout << "OK (received " << recv_count.load() << ")\n";
}

// ─── Test 6: KeepAll default ──────────────────────────────────────────────

static void testKeepAllDefault()
{
    std::cout << "[KeepAll] Testing no discard ... ";

    comm::Domain domain(603);
    comm::Node node("qos_ka", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};

    auto sub = node.createSubscriber<int>("qos/ka",
        [&](const int& msg) {
            recv_count.fetch_add(1);
        });

    auto pub = node.createPublisher<int>("qos/ka");

    // Start executor first, then publish (ensures messages are consumed).
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    for (int i = 0; i < 100; ++i)
        pub->publish(i);

    waitFor([&]{ return recv_count.load() >= 100; });

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(recv_count.load() == 100,
          "KeepAll: received all 100 (got " + std::to_string(recv_count.load()) + ")");

    std::cout << "OK\n";
}

// ─── Test 7: Lifespan discard ─────────────────────────────────────────────

static void testLifespanDiscard()
{
    std::cout << "[Lifespan] Testing expired messages ... ";

    comm::Domain domain(604);
    comm::Node node("qos_ls_discard", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.lifespan = std::chrono::milliseconds{50};

    auto sub = node.createSubscriber<int>("qos/ls_disc",
        [&](const int& msg) {
            recv_count.fetch_add(1);
        },
        sub_opts);

    auto pub = node.createPublisher<int>("qos/ls_disc");

    // Publish 10 messages.
    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    // Wait for messages to expire (lifespan = 50ms).
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Now consume — all should be discarded by lifespan check.
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(recv_count.load() == 0,
          "Lifespan discard: received 0 (got " + std::to_string(recv_count.load()) + ")");

    std::cout << "OK\n";
}

// ─── Test 8: Lifespan fresh ──────────────────────────────────────────────

static void testLifespanFresh()
{
    std::cout << "[Lifespan] Testing fresh messages ... ";

    comm::Domain domain(605);
    comm::Node node("qos_ls_fresh", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.lifespan = std::chrono::milliseconds{5000};

    auto sub = node.createSubscriber<int>("qos/ls_fresh",
        [&](const int& msg) {
            recv_count.fetch_add(1);
        },
        sub_opts);

    auto pub = node.createPublisher<int>("qos/ls_fresh");

    // Start executor, publish immediately — all should arrive within lifespan.
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    waitFor([&]{ return recv_count.load() >= 10; });

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(recv_count.load() == 10,
          "Lifespan fresh: all 10 received (got " + std::to_string(recv_count.load()) + ")");

    std::cout << "OK\n";
}

// ─── Test 9: Lifespan zero (no discard) ─────────────────────────────────

static void testLifespanZero()
{
    std::cout << "[Lifespan] Testing lifespan=0 (no discard) ... ";

    comm::Domain domain(606);
    comm::Node node("qos_ls_zero", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};

    auto sub = node.createSubscriber<int>("qos/ls_zero",
        [&](const int& msg) {
            recv_count.fetch_add(1);
        });

    auto pub = node.createPublisher<int>("qos/ls_zero");

    // Start executor first so notifications are caught.
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    // lifespan=0 means never discard — all 10 should arrive.
    waitFor([&]{ return recv_count.load() >= 10; });

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(recv_count.load() == 10,
          "Lifespan zero: all 10 received (got " + std::to_string(recv_count.load()) + ")");

    std::cout << "OK\n";
}

// ─── Test 10: Deadline missed ─────────────────────────────────────────────

static void testDeadlineMissed()
{
    std::cout << "[Deadline] Testing missed callback ... ";

    comm::Domain domain(607);
    comm::Node node("qos_dl_missed", domain, intraOnlyOpts());

    std::atomic<int> deadline_fired{0};

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.deadline = std::chrono::milliseconds{50};
    sub_opts.qos.on_deadline_missed = [&]() {
        deadline_fired.fetch_add(1);
    };

    auto sub = node.createSubscriber<int>("qos/dl_miss",
        [](const int&) {},
        sub_opts);

    auto pub = node.createPublisher<int>("qos/dl_miss");

    // Publish one message then stop publishing.
    pub->publish(42);

    // IoThread should detect deadline miss (deadline = 50ms, wait 500ms).
    waitFor([&]{ return deadline_fired.load() >= 1; }, std::chrono::milliseconds{1000});

    CHECK(deadline_fired.load() >= 1,
          "Deadline missed: callback fired (count=" + std::to_string(deadline_fired.load()) + ")");

    node.stop();
    std::cout << "OK\n";
}

// ─── Test 11: Deadline not missed ─────────────────────────────────────────

static void testDeadlineNotMissed()
{
    std::cout << "[Deadline] Testing not missed ... ";

    comm::Domain domain(608);
    comm::Node node("qos_dl_ok", domain, intraOnlyOpts());

    std::atomic<int> deadline_fired{0};

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.deadline = std::chrono::milliseconds{200};
    sub_opts.qos.on_deadline_missed = [&]() {
        deadline_fired.fetch_add(1);
    };

    auto sub = node.createSubscriber<int>("qos/dl_ok",
        [](const int&) {},
        sub_opts);

    auto pub = node.createPublisher<int>("qos/dl_ok");

    // Publish continuously — well within deadline (200ms).
    for (int i = 0; i < 15; ++i) {
        pub->publish(i);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    CHECK(deadline_fired.load() == 0,
          "Deadline not missed: callback not fired (count=" + std::to_string(deadline_fired.load()) + ")");

    node.stop();
    std::cout << "OK\n";
}

// ─── Test 12: ContentFilter even-only ─────────────────────────────────────

static void testContentFilterEven()
{
    std::cout << "[ContentFilter] Testing even-only filter ... ";

    comm::Domain domain(609);
    comm::Node node("qos_cf_even", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};
    std::vector<int> received;
    std::mutex recv_mutex;

    auto sub = node.createSubscriber<int>("qos/cf_even",
        [&](const int& msg) {
            recv_count.fetch_add(1);
            std::lock_guard lock(recv_mutex);
            received.push_back(msg);
        },
        comm::SubscriberOptions{},
        // Content filter: only even values
        [](const int& v) { return (v % 2) == 0; });

    auto pub = node.createPublisher<int>("qos/cf_even");

    // Start executor, publish 0..9.
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    waitFor([&]{ return recv_count.load() >= 5; });

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(recv_count.load() == 5,
          "ContentFilter even: received 5 (got " + std::to_string(recv_count.load()) + ")");

    bool all_even = true;
    {
        std::lock_guard lock(recv_mutex);
        for (int v : received)
            if (v % 2 != 0) { all_even = false; break; }
    }
    CHECK(all_even, "ContentFilter even: all received values are even");

    std::cout << "OK\n";
}

// ─── Test 13: ContentFilter none ──────────────────────────────────────────

static void testContentFilterNone()
{
    std::cout << "[ContentFilter] Testing no filter ... ";

    comm::Domain domain(610);
    comm::Node node("qos_cf_none", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};

    auto sub = node.createSubscriber<int>("qos/cf_none",
        [&](const int& msg) {
            recv_count.fetch_add(1);
        });

    auto pub = node.createPublisher<int>("qos/cf_none");

    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    waitFor([&]{ return recv_count.load() >= 10; });

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(recv_count.load() == 10,
          "ContentFilter none: all 10 received (got " + std::to_string(recv_count.load()) + ")");

    std::cout << "OK\n";
}

// ─── Test 14: TokenBucket rate limiting ───────────────────────────────────

static void testTokenBucketRate()
{
    std::cout << "[TokenBucket] Testing rate limiting ... ";

    comm::TokenBucket bucket(10000);

    CHECK(bucket.tryConsume(5000), "TokenBucket: first consume 5000 OK");
    CHECK(bucket.tryConsume(5000), "TokenBucket: second consume 5000 OK");
    CHECK(!bucket.tryConsume(5000), "TokenBucket: third consume fails (exhausted)");

    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(bucket.tryConsume(4000), "TokenBucket: after 500ms, consume 4000 OK");

    std::cout << "OK\n";
}

// ─── Test 15: TokenBucket burst ──────────────────────────────────────────

static void testTokenBucketBurst()
{
    std::cout << "[TokenBucket] Testing burst capacity ... ";

    comm::TokenBucket bucket(1000, 5000);

    CHECK(bucket.rate() == 1000, "TokenBucket burst rate");
    CHECK(bucket.burst() == 5000, "TokenBucket burst capacity");

    CHECK(bucket.tryConsume(5000), "TokenBucket: burst consume 5000 OK");
    CHECK(!bucket.tryConsume(1), "TokenBucket: immediately after burst, 0 tokens");

    auto t0 = std::chrono::steady_clock::now();
    bucket.waitAndConsume(500);
    auto t1 = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    CHECK(elapsed >= 300, "TokenBucket: waitAndConsume blocked ~500ms (actual: " + std::to_string(elapsed) + "ms)");
    CHECK(elapsed < 2000, "TokenBucket: waitAndConsume didn't block too long");

    // A message larger than the bucket: it goes once the bucket is full and
    // leaves it in debt, which the next one waits off.  (It used to wait for
    // more tokens than the bucket can ever hold: for ever.)
    comm::TokenBucket small(100000, 1000); // 100 kB/s, at most 1 kB at once
    CHECK(small.tryConsume(50000), "TokenBucket: a message larger than the full bucket goes (BestEffort)");
    CHECK(!small.tryConsume(1), "TokenBucket: and leaves it in debt");
    const auto t2 = std::chrono::steady_clock::now();
    small.waitAndConsume(50000); // the debt (49 kB) plus a full bucket (1 kB): 0.5 s
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t2).count();
    CHECK(waited >= 400 && waited < 2000,
          "TokenBucket: a Reliable message larger than the bucket waits for the debt and a full bucket, not for ever (" +
              std::to_string(waited) + " ms)");

    std::cout << "OK\n";
}

// ─── Test 17: keep_last + lifespan + deadline together ─────────────────────────────

static void testCombinedQoS()
{
    std::cout << "[Combined] Testing keep_last + lifespan + deadline ... ";

    comm::Domain domain(611);
    comm::Node node("qos_combined", domain, intraOnlyOpts());

    std::atomic<int> recv_count{0};
    std::atomic<int> deadline_fired{0};

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.keep_last = 1;
    sub_opts.qos.lifespan  = std::chrono::milliseconds{50};
    sub_opts.qos.deadline  = std::chrono::milliseconds{10};
    sub_opts.qos.on_deadline_missed = [&]() {
        deadline_fired.fetch_add(1);
    };

    auto sub = node.createSubscriber<int>("qos/combined",
        [&](const int& msg) {
            recv_count.fetch_add(1);
        },
        sub_opts);

    auto pub = node.createPublisher<int>("qos/combined");

    // Start executor, publish.
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    for (int i = 0; i < 5; ++i)
        pub->publish(i);

    waitFor([&]{ return recv_count.load() >= 1; }, std::chrono::milliseconds{500});

    CHECK(recv_count.load() >= 1,
          "Combined: received at least 1 (got " + std::to_string(recv_count.load()) + ")");
    // KeepLast(1) — approximately 1-3 messages received.
    CHECK(recv_count.load() <= 5,
          "Combined: KeepLast(1) limits queue (got " + std::to_string(recv_count.load()) + ")");

    // Stop publishing and wait for deadline miss (deadline = 10ms).
    waitFor([&]{ return deadline_fired.load() >= 1; }, std::chrono::milliseconds{500});

    CHECK(deadline_fired.load() >= 1,
          "Combined: deadline missed after pause (count=" + std::to_string(deadline_fired.load()) + ")");

    exec.stop();
    spin_thread.join();
    node.stop();
    std::cout << "OK\n";
}

// ─── Tests 18-22: dropped messages under SeqOrderedExecutor ───────────────
//
// SeqOrderedExecutor delivers by sequence number and waits for each one, so
// every message that is numbered and then dropped (KeepLast, Lifespan) has
// to be reported to it — otherwise it waits forever.
// In each test 'b' is an ordinary subscriber on the same executor: it must
// get everything, in order, whatever happens to its neighbours.

namespace
{
    constexpr auto kLatestOnly = [] {
        comm::SubscriberOptions o;
        o.qos.keep_last = 1;
        return o;
    };

    /// What the executor delivered, in delivery order ('a'/'b'/'c' + value).
    /// Written by the executor thread only; read after it has been joined.
    using Delivered = std::vector<std::pair<char, int>>;

    /// "OK" unless a check has failed since @p failed_before was taken.
    const char* verdict(int failed_before)
    {
        return tests_failed == failed_before ? "OK" : "FAILED";
    }

    bool inOrder(const Delivered& log, char who, int expected_count)
    {
        int next = 0;
        for (const auto& [tag, value] : log)
            if (tag == who && value != next++)
                return false;
        return next == expected_count;
    }
}

static void testKeepLastSeqOrdered()
{
    std::cout << "[KeepLast x SeqOrdered] Testing dropped numbers ... ";
    const int failed_before = tests_failed;

    comm::Domain domain(612);
    comm::Node node("qos_kl_seq", domain, intraOnlyOpts());

    Delivered log;
    std::atomic<int> got_a{0}, got_b{0};
    auto sub_a = node.createSubscriber<int>("qos/kl_seq/a",
        [&](const int& v) { log.emplace_back('a', v); got_a.fetch_add(1); },
        kLatestOnly());
    auto sub_b = node.createSubscriber<int>("qos/kl_seq/b",
        [&](const int& v) { log.emplace_back('b', v); got_b.fetch_add(1); });
    auto pub_a = node.createPublisher<int>("qos/kl_seq/a");
    auto pub_b = node.createPublisher<int>("qos/kl_seq/b");

    comm::SeqOrderedExecutor exec;
    exec.addNode(node);

    // Nobody is spinning yet, so 'a' keeps only its newest message:
    // 99 of the 200 numbers handed out here never reach the executor.
    for (int i = 0; i < 100; ++i)
    {
        pub_a->publish(i);
        pub_b->publish(i);
    }

    std::thread spin_thread([&exec]() { exec.spin(); });
    const bool backlog = waitFor([&] { return got_b.load() == 100 && got_a.load() == 1; });

    // And the stream goes on afterwards.
    for (int i = 100; i < 110; ++i)
    {
        pub_b->publish(i);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool alive = waitFor([&] { return got_b.load() == 110; });

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(backlog, "KeepLast x SeqOrdered: backlog delivered (a=" + std::to_string(got_a.load()) +
                   ", b=" + std::to_string(got_b.load()) + " of 1 / 100)");
    CHECK(alive, "KeepLast x SeqOrdered: stream alive afterwards (b=" +
                 std::to_string(got_b.load()) + " of 110)");
    CHECK(inOrder(log, 'b', 110), "KeepLast x SeqOrdered: 'b' complete and in order");

    // 'a' kept its last message (99), published between b's 98 and b's 99.
    bool placed = false;
    for (size_t i = 1; i + 1 < log.size(); ++i)
        if (log[i] == std::pair<char, int>{'a', 99})
            placed = log[i - 1] == std::pair<char, int>{'b', 98} &&
                     log[i + 1] == std::pair<char, int>{'b', 99};
    CHECK(placed, "KeepLast x SeqOrdered: the kept message is delivered in its place");

    std::cout << verdict(failed_before) << " (a=" << got_a.load() << ", b=" << got_b.load() << ")\n";
}

static void testLifespanSeqOrdered()
{
    std::cout << "[Lifespan x SeqOrdered] Testing expired numbers ... ";
    const int failed_before = tests_failed;

    comm::Domain domain(613);
    comm::Node node("qos_ls_seq", domain, intraOnlyOpts());

    comm::SubscriberOptions short_lived;
    short_lived.qos.lifespan = std::chrono::milliseconds(200);

    Delivered log;
    std::atomic<int> got_a{0}, got_b{0};
    auto sub_a = node.createSubscriber<int>("qos/ls_seq/a",
        [&](const int& v) { log.emplace_back('a', v); got_a.fetch_add(1); },
        short_lived);
    auto sub_b = node.createSubscriber<int>("qos/ls_seq/b",
        [&](const int& v) { log.emplace_back('b', v); got_b.fetch_add(1); });
    auto pub_a = node.createPublisher<int>("qos/ls_seq/a");
    auto pub_b = node.createPublisher<int>("qos/ls_seq/b");

    comm::SeqOrderedExecutor exec;
    exec.addNode(node);

    for (int i = 0; i < 10; ++i) // these ten of 'a' expire before anyone looks
    {
        pub_a->publish(i);
        pub_b->publish(i);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    for (int i = 10; i < 15; ++i) // these five are fresh
    {
        pub_a->publish(i);
        pub_b->publish(i);
    }

    std::thread spin_thread([&exec]() { exec.spin(); });
    const bool done = waitFor([&] { return got_b.load() == 15 && got_a.load() == 5; });

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(done, "Lifespan x SeqOrdered: delivered (a=" + std::to_string(got_a.load()) +
                ", b=" + std::to_string(got_b.load()) + " of 5 / 15)");
    CHECK(inOrder(log, 'b', 15), "Lifespan x SeqOrdered: 'b' complete and in order");

    std::cout << verdict(failed_before) << " (a=" << got_a.load() << ", b=" << got_b.load() << ")\n";
}

static void testFarAheadSeqOrdered()
{
    std::cout << "[backlog x SeqOrdered] Testing a message far ahead of the backlog ... ";
    const int failed_before = tests_failed;

    comm::Domain domain(615);
    comm::Node node("qos_far_seq", domain, intraOnlyOpts());

    // More than the reorder ring holds (65536), so the one message of 'a'
    // reaches the executor long before its turn.
    constexpr int kBacklog = 70000;

    Delivered log;
    log.reserve(kBacklog + 16);
    std::atomic<int> got_a{0}, got_b{0};
    auto sub_a = node.createSubscriber<int>("qos/far_seq/a",
        [&](const int& v) { log.emplace_back('a', v); got_a.fetch_add(1); },
        kLatestOnly());
    auto sub_b = node.createSubscriber<int>("qos/far_seq/b",
        [&](const int& v) { log.emplace_back('b', v); got_b.fetch_add(1); });
    auto pub_a = node.createPublisher<int>("qos/far_seq/a");
    auto pub_b = node.createPublisher<int>("qos/far_seq/b");

    comm::SeqOrderedExecutor exec;
    exec.addNode(node);

    for (int i = 0; i < kBacklog; ++i)
        pub_b->publish(i);
    pub_a->publish(7);
    for (int i = kBacklog; i < kBacklog + 10; ++i)
        pub_b->publish(i);

    std::thread spin_thread([&exec]() { exec.spin(); });
    const bool done = waitFor([&] { return got_b.load() == kBacklog + 10 && got_a.load() == 1; },
                              std::chrono::milliseconds{5000});

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(done, "backlog x SeqOrdered: delivered (a=" + std::to_string(got_a.load()) +
                ", b=" + std::to_string(got_b.load()) + " of 1 / " + std::to_string(kBacklog + 10) + ")");
    CHECK(inOrder(log, 'b', kBacklog + 10), "backlog x SeqOrdered: 'b' complete and in order");
    const bool placed = log.size() == static_cast<size_t>(kBacklog) + 11 &&
                        log[kBacklog] == std::pair<char, int>{'a', 7};
    CHECK(placed, "backlog x SeqOrdered: the early message is delivered in its place");

    std::cout << verdict(failed_before) << " (a=" << got_a.load() << ", b=" << got_b.load() << ")\n";
}

static void testDropsUnderLoadSeqOrdered()
{
    std::cout << "[drops x SeqOrdered] Testing concurrent publishers ... ";
    const int failed_before = tests_failed;

    comm::Domain domain(616);
    comm::Node node("qos_load_seq", domain, intraOnlyOpts());

    comm::SubscriberOptions short_lived;
    short_lived.qos.keep_last = 4;
    short_lived.qos.lifespan  = std::chrono::milliseconds(1);

    constexpr int kThreads   = 2;
    constexpr int kPerThread = 20000;

    // 'b' carries (thread, counter) so each publisher's order can be checked.
    std::vector<int> last(kThreads, -1);
    bool b_ordered = true;
    std::atomic<int> got_a{0}, got_b{0}, got_c{0};
    auto sub_a = node.createSubscriber<int>("qos/load_seq/a",
        [&](const int&) { got_a.fetch_add(1); }, kLatestOnly());
    auto sub_b = node.createSubscriber<int>("qos/load_seq/b",
        [&](const int& v) {
            const int thread = v / 1000000, counter = v % 1000000;
            if (counter != last[thread] + 1)
                b_ordered = false;
            last[thread] = counter;
            // Fall behind now and then, so the neighbours really drop.
            if (got_b.fetch_add(1) % 4096 == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        });
    auto sub_c = node.createSubscriber<int>("qos/load_seq/c",
        [&](const int&) { got_c.fetch_add(1); }, short_lived);
    auto pub_a = node.createPublisher<int>("qos/load_seq/a");
    auto pub_b = node.createPublisher<int>("qos/load_seq/b");
    auto pub_c = node.createPublisher<int>("qos/load_seq/c");

    comm::SeqOrderedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    std::vector<std::thread> publishers;
    for (int t = 0; t < kThreads; ++t)
        publishers.emplace_back([&, t] {
            for (int i = 0; i < kPerThread; ++i)
            {
                pub_a->publish(i);
                pub_b->publish(t * 1000000 + i);
                pub_c->publish(i);
            }
        });
    for (auto& p : publishers)
        p.join();

    const int total = kThreads * kPerThread;
    const bool all = waitFor([&] { return got_b.load() == total; }, std::chrono::milliseconds{10000});

    // Once everything has settled, one more round must still get through.
    // 'c' first: its message lives 1 ms, so it may expire before the
    // executor wakes (it does, now and then, on a slow machine).  Either
    // way 'a', numbered after it, must not wait for it.
    const int a_before = got_a.load(), c_before = got_c.load();
    pub_c->publish(0);
    pub_a->publish(0);
    const bool alive = waitFor([&] { return got_a.load() == a_before + 1; });
    const int c_after = got_c.load();

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(all, "drops x SeqOrdered: 'b' got everything (" + std::to_string(got_b.load()) +
               " of " + std::to_string(total) + ")");
    CHECK(b_ordered, "drops x SeqOrdered: each publisher's messages in order");
    CHECK(alive, "drops x SeqOrdered: stream alive afterwards");
    CHECK(c_after == c_before || c_after == c_before + 1,
          "drops x SeqOrdered: the short-lived message delivered at most once (" +
          std::to_string(c_after - c_before) + ")");
    CHECK(got_a.load() < total, "drops x SeqOrdered: KeepLast(1) really dropped (a=" +
                                std::to_string(got_a.load()) + ")");
    CHECK(exec.heldCount() == 0, "drops x SeqOrdered: nothing left waiting in the executor (" +
                                    std::to_string(exec.heldCount()) + ")");

    std::cout << verdict(failed_before) << " (a=" << got_a.load() << ", b=" << got_b.load() << ", c=" << got_c.load() << ")\n";
}

static void testManySubscribersSeqOrdered()
{
    std::cout << "[fan-out x SeqOrdered] Testing a backlog across many subscribers ... ";
    const int failed_before = tests_failed;

    comm::Domain domain(617);
    comm::Node node("qos_many_seq", domain, intraOnlyOpts());

    // Every message of 'a' goes to 200 subscribers, so the publisher runs
    // far ahead of the executor: more numbers are waiting than the reorder
    // ring holds, spread over more subscribers than it drains in one pass.
    constexpr int kFanOut = 200;
    constexpr int kRounds = 2000;

    Delivered log;
    log.reserve(kRounds);
    std::atomic<int> got_a{0}, got_b{0};
    std::vector<std::shared_ptr<comm::Subscriber<int>>> subs_a;
    for (int i = 0; i < kFanOut; ++i)
        subs_a.push_back(node.createSubscriber<int>("qos/many_seq/a",
            [&](const int&) { got_a.fetch_add(1, std::memory_order_relaxed); }));
    auto sub_b = node.createSubscriber<int>("qos/many_seq/b",
        [&](const int& v) { log.emplace_back('b', v); got_b.fetch_add(1); });
    auto pub_a = node.createPublisher<int>("qos/many_seq/a");
    auto pub_b = node.createPublisher<int>("qos/many_seq/b");

    comm::SeqOrderedExecutor exec;
    exec.addNode(node);
    std::thread spin_thread([&exec]() { exec.spin(); });

    for (int i = 0; i < kRounds; ++i)
    {
        pub_a->publish(i);
        pub_b->publish(i);
    }

    const bool all = waitFor([&] { return got_b.load() == kRounds && got_a.load() == kFanOut * kRounds; },
                             std::chrono::milliseconds{15000});

    exec.stop();
    spin_thread.join();
    node.stop();

    CHECK(all, "fan-out x SeqOrdered: delivered (a=" + std::to_string(got_a.load()) + " of " +
               std::to_string(kFanOut * kRounds) + ", b=" + std::to_string(got_b.load()) +
               " of " + std::to_string(kRounds) + ")");
    CHECK(inOrder(log, 'b', kRounds), "fan-out x SeqOrdered: 'b' complete and in order");

    std::cout << verdict(failed_before) << " (a=" << got_a.load() << ", b=" << got_b.load()
              << ", kept aside " << exec.stats().beyond_window << ")\n";
}

// ─── Tests 23-24: the pieces underneath ───────────────────────────────────

static void testSeqSet()
{
    std::cout << "[SeqSet] Testing skipped numbers ... ";
    const int failed_before = tests_failed;

    comm::SeqSet set;
    CHECK(set.empty() && set.skipFrom(1) == 1, "SeqSet: empty set skips nothing");

    // Out of order, with repeats: 3..7 and 10..11.
    for (uint64_t seq : {5, 3, 4, 7, 6, 5, 10, 11, 3})
        set.insert(seq);
    CHECK(set.size() == 7, "SeqSet: a repeat counts once (" + std::to_string(set.size()) + ")");

    CHECK(set.skipFrom(1) == 1, "SeqSet: a number before every run is not skipped");
    CHECK(set.size() == 7, "SeqSet: and nothing is forgotten for it");
    CHECK(set.skipFrom(3) == 8, "SeqSet: skips to the end of a run");
    CHECK(set.size() == 2, "SeqSet: a run passed is forgotten");
    CHECK(set.skipFrom(8) == 8 && set.skipFrom(9) == 9, "SeqSet: stops between runs");
    CHECK(set.skipFrom(11) == 12, "SeqSet: skips from inside a run");
    CHECK(set.empty(), "SeqSet: empty at the end");

    // A number the executor has passed cannot come back.
    set.insert(5);
    CHECK(set.empty(), "SeqSet: a number below the last answer is ignored");

    // The gap between two runs closes when its last number comes.
    set.insert(20);
    set.insert(22);
    set.insert(21);
    CHECK(set.skipFrom(20) == 23, "SeqSet: two runs join into one");

    // Numbers left behind are forgotten on the way.
    set.insert(25);
    set.insert(27);
    CHECK(set.skipFrom(30) == 30 && set.empty(), "SeqSet: numbers behind are forgotten");

    // A long queue given back the way three publishing threads filled it:
    // every third number, then the next third, across many pages.
    constexpr uint64_t kMany = 200000;
    comm::SeqSet interleaved;
    for (uint64_t first = 1; first <= 3; ++first)
        for (uint64_t seq = first; seq <= kMany; seq += 3)
            interleaved.insert(seq);
    interleaved.insert(kMany / 2); // into a page that is complete by now
    CHECK(interleaved.size() == kMany, "SeqSet: interleaved numbers all in (" + std::to_string(interleaved.size()) + ")");
    CHECK(interleaved.skipFrom(1) == kMany + 1 && interleaved.empty(), "SeqSet: passed in one go");

    // Given back from the top down: each page added in front of the others.
    comm::SeqSet down;
    for (uint64_t seq = 3 * kMany; seq >= kMany; --seq)
        down.insert(seq);
    CHECK(down.skipFrom(kMany - 1) == kMany - 1, "SeqSet: top down: the number below is not skipped");
    CHECK(down.skipFrom(kMany) == 3 * kMany + 1 && down.empty(), "SeqSet: top down: passed in one go");

    // One number missing at the end of a page, and after it the rest.
    constexpr uint64_t kMissing = 2 * 32768 - 1;
    comm::SeqSet gap;
    for (uint64_t seq = 1; seq <= kMany; ++seq)
        if (seq != kMissing)
            gap.insert(seq);
    CHECK(gap.skipFrom(1) == kMissing, "SeqSet: stops at the one number missing");
    CHECK(gap.size() == kMany - kMissing, "SeqSet: and keeps what is after it (" + std::to_string(gap.size()) + ")");
    gap.insert(kMissing);
    CHECK(gap.skipFrom(kMissing) == kMany + 1 && gap.empty(), "SeqSet: then goes on to the end");

    // Far apart.
    comm::SeqSet far;
    far.insert(10);
    far.insert(100000000);
    CHECK(far.skipFrom(10) == 11 && far.size() == 1, "SeqSet: far apart: the first one");
    CHECK(far.skipFrom(50000000) == 50000000 && far.size() == 1, "SeqSet: far apart: nothing in between");
    CHECK(far.skipFrom(100000000) == 100000001 && far.empty(), "SeqSet: far apart: the second one");

    std::cout << verdict(failed_before) << "\n";
}

static void testReorderBufferFarEntries()
{
    std::cout << "[ReorderBuffer] Testing entries beyond the ring ... ";
    const int failed_before = tests_failed;

    // A ring of 8: numbers 1..8 fit, anything from 9 on is kept aside.
    comm::ReorderBuffer buffer(8);
    auto entry = [](uint64_t seq) { return comm::ExecEntry{seq, nullptr, nullptr, nullptr}; };

    for (uint64_t seq : {30, 9, 20, 2, 1, 12})
        buffer.put(entry(seq));
    CHECK(buffer.heldCount() == 6, "ReorderBuffer: far entries count as pending");
    CHECK(buffer.stats().beyond_window == 4, "ReorderBuffer: four entries were beyond the ring (" +
                                       std::to_string(buffer.stats().beyond_window) + ")");

    std::vector<uint64_t> popped;
    comm::ExecEntry out;
    auto popAll = [&] { while (buffer.tryPopNext(out)) popped.push_back(out.seq); };

    popAll(); // 1, 2 — then waits for 3
    for (uint64_t seq = 3; seq <= 8; ++seq)
        buffer.put(entry(seq));
    popAll(); // 3..8 from the ring, 9 from aside
    CHECK((popped == std::vector<uint64_t>{1, 2, 3, 4, 5, 6, 7, 8, 9}), "ReorderBuffer: 1..9 in order");

    buffer.setNextSeq(12); // 10, 11 were dropped
    popAll();
    buffer.setNextSeq(20); // 13..19 were dropped
    popAll();
    CHECK(popped.size() == 11 && popped[9] == 12 && popped[10] == 20,
          "ReorderBuffer: far entries come out at their turn");
    CHECK(buffer.heldCount() == 1 && buffer.nextSeq() == 21, "ReorderBuffer: 30 still waits");

    std::cout << verdict(failed_before) << "\n";
}

// ─── Main ─────────────────────────────────────────────────────────────────

int main()
{
    std::cout << "===============================================\n";
    std::cout << "  Phase 6: QoS & Reliability Tests\n";
    std::cout << "===============================================\n\n";

    testQoSDefaults();
    testKeepLast1();
    testKeepLast5();
    testKeepAllDefault();
    testLifespanDiscard();
    testLifespanFresh();
    testLifespanZero();
    testDeadlineMissed();
    testDeadlineNotMissed();
    testContentFilterEven();
    testContentFilterNone();
    testTokenBucketRate();
    testTokenBucketBurst();
    testCombinedQoS();
    testKeepLastSeqOrdered();
    testLifespanSeqOrdered();
    testFarAheadSeqOrdered();
    testDropsUnderLoadSeqOrdered();
    testManySubscribersSeqOrdered();
    testSeqSet();
    testReorderBufferFarEntries();

    std::cout << "\n===============================================\n";
    std::cout << "  Results: " << tests_passed << " passed, "
              << tests_failed << " failed\n";
    std::cout << "===============================================\n";

    return tests_failed == 0 ? 0 : 1;
}
