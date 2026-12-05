/**
 * @file executor_feature_test.cpp
 * @brief Executor feature tests covering undertested scenarios:
 *
 *  1. Cross-executor communication (same topic, different executors)
 *  2. Executor lifecycle (stop/restart, idempotent stop, destroy during spin)
 *  3. spinSome vs spin consistency (both consume all messages)
 *  4. Callback group mixing (Reentrant + MutuallyExclusive in same executor)
 *  5. Chain/pipeline topology (A→B→C message forwarding)
 *  6. Empty queue spinSome (returns immediately)
 *  7. Multi-node sharing one executor
 *  8. Late subscriber (subscriber created after messages published)
 * 11. Messages arriving just as the executor stops spinning and goes to sleep
 * 12. EventCount, 13. Gate, 14. spinOnce()
 * 15. stop() before spin() has begun
 * 16. One thread at a time (spinSome/spinOnce from another thread or a callback)
 * 17. spinSome()/spinOnce() under overload
 * 18. Two executors asking each other at once (callbacks removing each other's nodes)
 * 19. MultiThreaded with more ready at once than a bounded pool queue holds, workers waiting for it
 */

#include <algorithm>
#include <iostream>
#include <thread>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <vector>
#include <mutex>
#include <cassert>
#include <memory>
#include <random>
#include <set>
#include <string>

#include <lux/communication/Node.hpp>
#include <lux/communication/CallbackGroup.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/executor/MultiThreadedExecutor.hpp>
#include <lux/communication/executor/SeqOrderedExecutor.hpp>
#include <lux/communication/executor/TimeOrderedExecutor.hpp>
#include <lux/communication/detail/EventCount.hpp>
#include <lux/communication/detail/Gate.hpp>

namespace comm = lux::communication;

static comm::NodeOptions intraOpts()
{
    return {.reach = lux::communication::Reach::Process};
}

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const char* name, const char* detail = nullptr)
{
    if (cond)
    {
        ++g_pass;
        std::cout << "  [PASS] " << name;
    }
    else
    {
        ++g_fail;
        std::cout << "  [FAIL] " << name;
    }
    if (detail)
        std::cout << " — " << detail;
    std::cout << "\n";
}

// ═══════════════════════════════════════════════════════════════
// Test 1: Cross-Executor Communication
//   Two nodes in same domain, each on a different executor,
//   subscribe to the same topic published by a third node.
// ═══════════════════════════════════════════════════════════════
static void testCrossExecutor()
{
    std::cout << "\n=== Test 1: Cross-Executor Communication ===\n";

    comm::Domain domain(100);
    comm::Node pub_node("pub", domain, intraOpts());
    comm::Node sub_node1("sub1", domain, intraOpts());
    comm::Node sub_node2("sub2", domain, intraOpts());

    constexpr int N = 10000;
    std::atomic<int> count1{0}, count2{0};

    auto pub = pub_node.createPublisher<int>("/cross_exec");
    auto sub1 = sub_node1.createSubscriber<int>("/cross_exec",
        [&](const int&) { count1.fetch_add(1, std::memory_order_relaxed); });
    auto sub2 = sub_node2.createSubscriber<int>("/cross_exec",
        [&](const int&) { count2.fetch_add(1, std::memory_order_relaxed); });

    // Executor 1: SingleThreaded for sub_node1
    comm::SingleThreadedExecutor exec1;
    exec1.addNode(sub_node1);

    // Executor 2: MultiThreaded for sub_node2
    comm::MultiThreadedExecutor exec2(2);
    exec2.addNode(sub_node2);

    std::thread t1([&] { exec1.spin(); });
    std::thread t2([&] { exec2.spin(); });

    for (int i = 0; i < N; ++i)
        pub->publish(i);

    // Wait for both to finish
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((count1.load() < N || count2.load() < N) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();

    exec1.stop(); exec2.stop();
    t1.join(); t2.join();

    check(count1.load() == N, "SingleThreaded subscriber got all msgs",
          (std::to_string(count1.load()) + "/" + std::to_string(N)).c_str());
    check(count2.load() == N, "MultiThreaded subscriber got all msgs",
          (std::to_string(count2.load()) + "/" + std::to_string(N)).c_str());

    pub_node.stop(); sub_node1.stop(); sub_node2.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 2: Executor Lifecycle
//   2a. Stop is idempotent — calling stop() twice should not crash
//   2b. Destroy executor during spin() — destructor stops cleanly
//   2c. Reuse node with new executor after old executor stopped
// ═══════════════════════════════════════════════════════════════
static void testExecutorLifecycle()
{
    std::cout << "\n=== Test 2: Executor Lifecycle ===\n";

    comm::Domain domain(101);
    comm::Node node("life", domain, intraOpts());

    std::atomic<int> count{0};
    auto pub = node.createPublisher<double>("/lifecycle");
    auto sub = node.createSubscriber<double>("/lifecycle",
        [&](const double&) { count.fetch_add(1, std::memory_order_relaxed); });

    // 2a: Idempotent stop
    {
        comm::SingleThreadedExecutor exec;
        exec.addNode(node);
        std::thread t([&] { exec.spin(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        exec.stop();
        exec.stop(); // second stop — should not crash
        t.join();
        exec.removeNode(node);
        check(true, "Idempotent stop() — no crash");
    }

    // 2b: Destroy executor while spin() is running
    count.store(0);
    {
        auto exec = std::make_unique<comm::SingleThreadedExecutor>();
        exec->addNode(node);
        // The executor, not the unique_ptr: reset() writes that before the
        // destructor waits for the spinning thread.
        std::thread t([raw = exec.get()] { raw->spin(); });
        pub->publish(1.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        exec.reset(); // destructor calls stop()
        t.join();
        check(count.load() >= 1, "Destroy during spin() — no crash, msgs delivered",
              (std::to_string(count.load()) + " received").c_str());
    }

    // 2c: Reuse node with new executor
    count.store(0);
    {
        comm::SingleThreadedExecutor exec2;
        exec2.addNode(node);
        std::thread t([&] { exec2.spin(); });

        for (int i = 0; i < 100; ++i) pub->publish(2.0);

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (count.load() < 100 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();

        exec2.stop(); t.join();
        exec2.removeNode(node);
        check(count.load() == 100, "Reuse node with new executor",
              (std::to_string(count.load()) + "/100").c_str());
    }

    node.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 3: spinSome vs spin Consistency
//   Both modes should deliver all messages eventually.
// ═══════════════════════════════════════════════════════════════
static void testSpinSomeVsSpin()
{
    std::cout << "\n=== Test 3: spinSome vs spin Consistency ===\n";
    constexpr int N = 50000;

    // 3a: spin() delivers all
    {
        comm::Domain domain(102);
        comm::Node node("spin_full", domain, intraOpts());
        std::atomic<int> count{0};
        auto pub = node.createPublisher<int>("/spin_test");
        auto sub = node.createSubscriber<int>("/spin_test",
            [&](const int&) { count.fetch_add(1, std::memory_order_relaxed); });

        comm::SingleThreadedExecutor exec;
        exec.addNode(node);
        std::thread t([&] { exec.spin(); });

        for (int i = 0; i < N; ++i) pub->publish(i);

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (count.load() < N && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();

        exec.stop(); t.join();
        check(count.load() == N, "spin() delivers all msgs",
              (std::to_string(count.load()) + "/" + std::to_string(N)).c_str());
        node.stop();
    }

    // 3b: spinSome() delivers all (caller loops)
    {
        comm::Domain domain(103);
        comm::Node node("spin_some", domain, intraOpts());
        std::atomic<int> count{0};
        auto pub = node.createPublisher<int>("/spin_test");
        auto sub = node.createSubscriber<int>("/spin_test",
            [&](const int&) { count.fetch_add(1, std::memory_order_relaxed); });

        comm::SingleThreadedExecutor exec;
        exec.addNode(node);

        std::thread pub_th([&] {
            for (int i = 0; i < N; ++i) pub->publish(i);
        });

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (count.load() < N && std::chrono::steady_clock::now() < deadline)
            exec.spinSome();

        pub_th.join();
        check(count.load() == N, "spinSome() delivers all msgs",
              (std::to_string(count.load()) + "/" + std::to_string(N)).c_str());
        node.stop();
    }

    // 3c: spinSome() on all 4 executor types
    auto testSpinSomeAll = [&](const char* label, auto& exec)
    {
        comm::Domain domain(104);
        comm::Node node("ss_all", domain, intraOpts());
        std::atomic<int> count{0};
        auto pub = node.createPublisher<int>("/spinsome_all");
        auto sub = node.createSubscriber<int>("/spinsome_all",
            [&](const int&) { count.fetch_add(1, std::memory_order_relaxed); });

        exec.addNode(node);

        constexpr int M = 5000;
        std::thread pub_th([&] {
            for (int i = 0; i < M; ++i) pub->publish(i);
        });

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (count.load() < M && std::chrono::steady_clock::now() < deadline)
            exec.spinSome();

        pub_th.join();
        exec.removeNode(node);
        std::string detail = std::to_string(count.load()) + "/" + std::to_string(M);
        check(count.load() == M, label, detail.c_str());
        node.stop();
    };

    {
        comm::MultiThreadedExecutor exec(2);
        testSpinSomeAll("spinSome() MultiThreaded", exec);
    }
    {
        comm::SeqOrderedExecutor exec;
        testSpinSomeAll("spinSome() SeqOrdered", exec);
    }
    {
        comm::TimeOrderedExecutor exec(std::chrono::nanoseconds{0});
        testSpinSomeAll("spinSome() TimeOrdered", exec);
    }
}

// ═══════════════════════════════════════════════════════════════
// Test 4: Callback Group Mixing
//   Reentrant + MutuallyExclusive groups in the same executor.
//   Reentrant callbacks can run concurrently;
//   MutuallyExclusive callbacks must not overlap.
// ═══════════════════════════════════════════════════════════════
static void testCallbackGroupMixing()
{
    std::cout << "\n=== Test 4: Callback Group Mixing ===\n";
    constexpr int N = 5000;

    comm::Domain domain(105);
    comm::Node node("cbg_mix", domain, intraOpts());

    // Reentrant group: allow concurrent access
    comm::CallbackGroup group_r(node, comm::CallbackGroupType::Reentrant);
    // MutuallyExclusive group: must serialize
    comm::CallbackGroup group_me(node, comm::CallbackGroupType::MutuallyExclusive);

    std::atomic<int> reentrant_count{0};
    std::atomic<int> max_concurrent{0};
    std::atomic<int> current_concurrent{0};

    auto sub_r1 = node.createSubscriber<int>("/cbg_mix",
        [&](const int&) {
            int c = current_concurrent.fetch_add(1, std::memory_order_relaxed) + 1;
            int prev = max_concurrent.load(std::memory_order_relaxed);
            while (c > prev && !max_concurrent.compare_exchange_weak(prev, c))
                ;
            reentrant_count.fetch_add(1, std::memory_order_relaxed);
            current_concurrent.fetch_sub(1, std::memory_order_relaxed);
        }, group_r);

    auto sub_r2 = node.createSubscriber<int>("/cbg_mix",
        [&](const int&) {
            int c = current_concurrent.fetch_add(1, std::memory_order_relaxed) + 1;
            int prev = max_concurrent.load(std::memory_order_relaxed);
            while (c > prev && !max_concurrent.compare_exchange_weak(prev, c))
                ;
            reentrant_count.fetch_add(1, std::memory_order_relaxed);
            current_concurrent.fetch_sub(1, std::memory_order_relaxed);
        }, group_r);

    std::atomic<int> me_count{0};
    std::atomic<bool> me_overlap{false};
    std::atomic<int> me_in_use{0};

    auto sub_me = node.createSubscriber<int>("/cbg_mix",
        [&](const int&) {
            int prev = me_in_use.fetch_add(1, std::memory_order_seq_cst);
            if (prev != 0)
                me_overlap.store(true, std::memory_order_relaxed);
            me_count.fetch_add(1, std::memory_order_relaxed);
            me_in_use.fetch_sub(1, std::memory_order_seq_cst);
        }, group_me);

    auto pub = node.createPublisher<int>("/cbg_mix");

    comm::MultiThreadedExecutor exec(4);
    exec.addNode(node);
    std::thread t([&] { exec.spin(); });

    for (int i = 0; i < N; ++i) pub->publish(i);

    int expected_r = N * 2; // two reentrant subscribers
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((reentrant_count.load() < expected_r || me_count.load() < N) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();

    exec.stop(); t.join();

    check(reentrant_count.load() == expected_r, "Reentrant subs got all msgs",
          (std::to_string(reentrant_count.load()) + "/" + std::to_string(expected_r)).c_str());
    check(me_count.load() == N, "MutExcl sub got all msgs",
          (std::to_string(me_count.load()) + "/" + std::to_string(N)).c_str());
    check(!me_overlap.load(), "MutExcl callbacks never overlapped");

    node.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 5: Chain/Pipeline Topology (A → B → C)
//   NodeA publishes to topic1; NodeB subscribes topic1, transforms,
//   publishes to topic2; NodeC subscribes topic2.
// ═══════════════════════════════════════════════════════════════
static void testChainTopology()
{
    std::cout << "\n=== Test 5: Chain/Pipeline Topology (A→B→C) ===\n";
    constexpr int N = 1000;

    comm::Domain domain(106);
    comm::Node nodeA("A", domain, intraOpts());
    comm::Node nodeB("B", domain, intraOpts());
    comm::Node nodeC("C", domain, intraOpts());

    auto pubA = nodeA.createPublisher<int>("/topic_ab");
    auto pubB = nodeB.createPublisher<int>("/topic_bc");

    std::atomic<int> final_count{0};
    std::vector<int> final_values;
    std::mutex final_mutex;

    auto subB = nodeB.createSubscriber<int>("/topic_ab",
        [&](const int& v) {
            pubB->publish(v * 2); // transform: double the value
        });

    auto subC = nodeC.createSubscriber<int>("/topic_bc",
        [&](const int& v) {
            {
                std::lock_guard lock(final_mutex);
                final_values.push_back(v);
            }
            final_count.fetch_add(1, std::memory_order_relaxed);
        });

    // All nodes share one executor
    comm::SingleThreadedExecutor exec;
    exec.addNode(nodeB);
    exec.addNode(nodeC);
    std::thread t([&] { exec.spin(); });

    for (int i = 0; i < N; ++i)
        pubA->publish(i);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (final_count.load() < N && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();

    exec.stop(); t.join();

    check(final_count.load() == N, "Pipeline delivered all msgs",
          (std::to_string(final_count.load()) + "/" + std::to_string(N)).c_str());

    // Verify transformation: all values should be even (original × 2)
    bool all_even = true;
    {
        std::lock_guard lock(final_mutex);
        for (int v : final_values)
            if (v % 2 != 0) { all_even = false; break; }
    }
    check(all_even, "Pipeline transformation correct (all values doubled)");

    nodeA.stop(); nodeB.stop(); nodeC.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 6: Empty Queue spinSome
//   Calling spinSome() with no pending messages should return
//   quickly (sub-millisecond).
// ═══════════════════════════════════════════════════════════════
static void testEmptySpinSome()
{
    std::cout << "\n=== Test 6: Empty Queue spinSome ===\n";

    comm::Domain domain(107);
    comm::Node node("empty", domain, intraOpts());
    auto sub = node.createSubscriber<int>("/empty_topic",
        [](const int&) { /* never called */ });

    auto testExec = [&](const char* label, auto& exec)
    {
        exec.addNode(node);
        auto t1 = std::chrono::steady_clock::now();
        for (int i = 0; i < 1000; ++i) exec.spinSome();
        auto t2 = std::chrono::steady_clock::now();
        exec.removeNode(node);

        double us = std::chrono::duration<double, std::micro>(t2 - t1).count();
        std::string detail = std::to_string(us / 1000.0) + " us/call";
        check(us < 100000, label, detail.c_str()); // 1000 calls < 100ms total
    };

    {
        comm::SingleThreadedExecutor exec;
        testExec("Empty spinSome() SingleThreaded", exec);
    }
    {
        comm::MultiThreadedExecutor exec(2);
        testExec("Empty spinSome() MultiThreaded", exec);
    }
    {
        comm::SeqOrderedExecutor exec;
        testExec("Empty spinSome() SeqOrdered", exec);
    }
    {
        comm::TimeOrderedExecutor exec(std::chrono::nanoseconds{0});
        testExec("Empty spinSome() TimeOrdered", exec);
    }

    node.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 7: Multi-Node Single Executor
//   Multiple nodes share the same executor. Messages on
//   different topics should all be delivered.
// ═══════════════════════════════════════════════════════════════
static void testMultiNodeSingleExecutor()
{
    std::cout << "\n=== Test 7: Multi-Node Single Executor ===\n";
    constexpr int N = 5000;

    comm::Domain domain(108);
    comm::Node nodeA("A", domain, intraOpts());
    comm::Node nodeB("B", domain, intraOpts());
    comm::Node nodeC("C", domain, intraOpts());

    std::atomic<int> countA{0}, countB{0}, countC{0};

    auto pubA = nodeA.createPublisher<int>("/topicA");
    auto subA = nodeA.createSubscriber<int>("/topicA",
        [&](const int&) { countA.fetch_add(1, std::memory_order_relaxed); });

    auto pubB = nodeB.createPublisher<int>("/topicB");
    auto subB = nodeB.createSubscriber<int>("/topicB",
        [&](const int&) { countB.fetch_add(1, std::memory_order_relaxed); });

    auto pubC = nodeC.createPublisher<int>("/topicC");
    auto subC = nodeC.createSubscriber<int>("/topicC",
        [&](const int&) { countC.fetch_add(1, std::memory_order_relaxed); });

    comm::SingleThreadedExecutor exec;
    exec.addNode(nodeA);
    exec.addNode(nodeB);
    exec.addNode(nodeC);
    std::thread t([&] { exec.spin(); });

    for (int i = 0; i < N; ++i)
    {
        pubA->publish(i);
        pubB->publish(i);
        pubC->publish(i);
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((countA.load() < N || countB.load() < N || countC.load() < N) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();

    exec.stop(); t.join();

    check(countA.load() == N, "NodeA received all",
          (std::to_string(countA.load()) + "/" + std::to_string(N)).c_str());
    check(countB.load() == N, "NodeB received all",
          (std::to_string(countB.load()) + "/" + std::to_string(N)).c_str());
    check(countC.load() == N, "NodeC received all",
          (std::to_string(countC.load()) + "/" + std::to_string(N)).c_str());

    nodeA.stop(); nodeB.stop(); nodeC.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 8: All 4 Executor Types — Correctness
//   Verify each executor type delivers exactly N messages.
// ═══════════════════════════════════════════════════════════════
static void testAllExecutorCorrectness()
{
    std::cout << "\n=== Test 8: All 4 Executor Types Correctness ===\n";
    constexpr int N = 20000;

    auto runTest = [](const char* label, auto& exec) {
        comm::Domain domain(110);
        comm::Node node("correct", domain, intraOpts());
        std::atomic<int> count{0};
        auto pub = node.createPublisher<int>("/correct");
        auto sub = node.createSubscriber<int>("/correct",
            [&](const int&) { count.fetch_add(1, std::memory_order_relaxed); });

        exec.addNode(node);
        std::thread t([&] { exec.spin(); });

        for (int i = 0; i < N; ++i) pub->publish(i);

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (count.load() < N && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();

        exec.stop(); t.join();
        exec.removeNode(node);

        std::string detail = std::to_string(count.load()) + "/" + std::to_string(N);
        check(count.load() == N, label, detail.c_str());
        node.stop();
    };

    {
        comm::SingleThreadedExecutor exec;
        runTest("SingleThreaded delivers all", exec);
    }
    {
        comm::MultiThreadedExecutor exec(4);
        runTest("MultiThreaded(4T) delivers all", exec);
    }
    {
        comm::SeqOrderedExecutor exec;
        runTest("SeqOrdered delivers all", exec);
    }
    {
        comm::TimeOrderedExecutor exec(std::chrono::nanoseconds{0});
        runTest("TimeOrdered(offset=0) delivers all", exec);
    }
}

// ═══════════════════════════════════════════════════════════════
// Test 9: Cross-Executor with SeqOrdered + TimeOrdered
//   Verify the original deadlock scenario (per-executor seq)
//   works correctly with different executor types.
// ═══════════════════════════════════════════════════════════════
static void testCrossExecutorSeqTime()
{
    std::cout << "\n=== Test 9: Cross-Executor SeqOrdered + TimeOrdered ===\n";
    constexpr int N = 5000;

    comm::Domain domain(111);
    comm::Node pubNode("pub", domain, intraOpts());
    comm::Node seqNode("seq", domain, intraOpts());
    comm::Node timeNode("time", domain, intraOpts());

    std::atomic<int> seq_count{0}, time_count{0};

    auto pub = pubNode.createPublisher<int>("/cross_st");
    auto sub_seq = seqNode.createSubscriber<int>("/cross_st",
        [&](const int&) { seq_count.fetch_add(1, std::memory_order_relaxed); });
    auto sub_time = timeNode.createSubscriber<int>("/cross_st",
        [&](const int&) { time_count.fetch_add(1, std::memory_order_relaxed); });

    comm::SeqOrderedExecutor exec_seq;
    exec_seq.addNode(seqNode);

    comm::TimeOrderedExecutor exec_time(std::chrono::nanoseconds{0});
    exec_time.addNode(timeNode);

    std::thread t1([&] { exec_seq.spin(); });
    std::thread t2([&] { exec_time.spin(); });

    for (int i = 0; i < N; ++i) pub->publish(i);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((seq_count.load() < N || time_count.load() < N) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();

    exec_seq.stop(); exec_time.stop();
    t1.join(); t2.join();

    check(seq_count.load() == N, "SeqOrdered subscriber",
          (std::to_string(seq_count.load()) + "/" + std::to_string(N)).c_str());
    check(time_count.load() == N, "TimeOrdered subscriber",
          (std::to_string(time_count.load()) + "/" + std::to_string(N)).c_str());

    pubNode.stop(); seqNode.stop(); timeNode.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 10: Stop from Callback
//   Executor.stop() called from within a subscriber callback.
// ═══════════════════════════════════════════════════════════════
static void testStopFromCallback()
{
    std::cout << "\n=== Test 10: Stop from Callback ===\n";

    comm::Domain domain(112);
    comm::Node node("stopcb", domain, intraOpts());

    std::atomic<int> count{0};
    comm::SingleThreadedExecutor exec;

    auto pub = node.createPublisher<int>("/stop_cb");
    auto sub = node.createSubscriber<int>("/stop_cb",
        [&](const int& v) {
            count.fetch_add(1, std::memory_order_relaxed);
            if (v == 42)
                exec.stop(); // stop from within callback
        });

    exec.addNode(node);
    std::thread t([&] { exec.spin(); });

    pub->publish(1);
    pub->publish(42); // triggers stop
    pub->publish(99); // may or may not be delivered

    t.join(); // should complete after stop

    check(count.load() >= 2, "Stop from callback — no deadlock",
          (std::to_string(count.load()) + " msgs processed").c_str());

    node.stop();
}

// ═══════════════════════════════════════════════════════════════
// Test 11: Messages arriving just as the executor stops spinning
//   With nothing to do the executor spins in user space for a while, then
//   sleeps on its semaphore; a publisher that hands it a subscriber right
//   then must still wake it, or it sleeps with work queued — and the
//   subscriber, flagged as ready, never asks again.  Two node/executor
//   pairs at once, messages at random intervals around that spin time.
// ═══════════════════════════════════════════════════════════════
template <typename Exec, typename... Args>
static void wakeupAtSpinBoundary(const char* label, Args... args)
{
    using Clock = std::chrono::steady_clock;
    constexpr int kPairs = 2;
    constexpr auto kRun = std::chrono::seconds(2);

    struct Pair
    {
        std::unique_ptr<comm::Node> node;
        std::unique_ptr<Exec> exec;
        std::shared_ptr<comm::Publisher<int>> pub;
        std::shared_ptr<comm::Subscriber<int>> sub;
        std::atomic<long long> sent{0}, got{0};
        std::thread spin, feed;
    };

    comm::Domain domain(113);
    std::atomic<bool> feeding{true};
    std::vector<std::unique_ptr<Pair>> pairs;
    for (int i = 0; i < kPairs; ++i)
    {
        auto p = std::make_unique<Pair>();
        Pair* raw = p.get();
        const std::string topic = "/wake_" + std::to_string(i);
        p->node = std::make_unique<comm::Node>("wake_" + std::to_string(i), domain, intraOpts());
        p->exec = std::make_unique<Exec>(args...);
        comm::Node& node = *p->node;
        p->sub = node.createSubscriber<int>(topic, [raw](const int&) { raw->got.fetch_add(1); });
        p->pub = node.createPublisher<int>(topic);
        p->exec->addNode(*p->node);
        p->spin = std::thread([raw] { raw->exec->spin(); });
        p->feed = std::thread([raw, i, &feeding] {
            std::mt19937 rng(1234u + static_cast<unsigned>(i));
            std::uniform_int_distribution<int> pause_us(50, 400);
            while (feeding.load())
            {
                raw->pub->publish(0);
                raw->sent.fetch_add(1);
                const auto until = Clock::now() + std::chrono::microseconds(pause_us(rng));
                while (Clock::now() < until)
                {
                }
            }
        });
        pairs.push_back(std::move(p));
    }

    // A pair that keeps publishing and has nothing delivered for a second is stuck.
    bool stuck = false;
    std::vector<long long> last(kPairs, -1);
    std::vector<Clock::time_point> since(kPairs, Clock::now());
    const auto end = Clock::now() + kRun;
    while (Clock::now() < end && !stuck)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const auto now = Clock::now();
        for (size_t i = 0; i < pairs.size(); ++i)
        {
            const long long got = pairs[i]->got.load();
            if (got != last[i])
            {
                last[i] = got;
                since[i] = now;
            }
            else if (now - since[i] > std::chrono::seconds(1))
            {
                stuck = true;
            }
        }
    }
    feeding.store(false);
    for (auto& p : pairs)
        p->feed.join();

    // What is on its way still arrives — unless an executor is asleep on it.
    auto delivered = [&] {
        for (auto& p : pairs)
            if (p->got.load() < p->sent.load())
                return false;
        return true;
    };
    const auto settle = Clock::now() + std::chrono::seconds(1);
    while (!delivered() && Clock::now() < settle)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    long long sent = 0, got = 0;
    for (auto& p : pairs)
    {
        sent += p->sent.load();
        got += p->got.load();
    }
    for (auto& p : pairs)
    {
        p->exec->stop(); // wakes a stuck one too
        p->spin.join();
        p->exec->removeNode(*p->node);
        p->node->stop();
    }

    const std::string detail = std::to_string(got) + " of " + std::to_string(sent) + " delivered" +
                               (stuck ? ", an executor stopped delivering" : "");
    check(!stuck && got == sent, label, detail.c_str());
}

static void testWakeupAtSpinBoundary()
{
    std::cout << "\n=== Test 11: Messages arriving as the executor stops spinning ===\n";
    wakeupAtSpinBoundary<comm::SingleThreadedExecutor>("SingleThreaded wakes for every message");
    wakeupAtSpinBoundary<comm::SeqOrderedExecutor>("SeqOrdered wakes for every message");
    wakeupAtSpinBoundary<comm::TimeOrderedExecutor>("TimeOrdered(offset=0) wakes for every message",
                                                    std::chrono::nanoseconds{0});
}

// ═══════════════════════════════════════════════════════════════
// ═══════════════════════════════════════════════════════════════
// Test 12: EventCount — no wake is lost
//   Two threads hand a token back and forth through two counters,
//   each waiting for the other with waitUntil() (no timeout).  A lost
//   notification would leave both asleep: the watchdog says so.
// ═══════════════════════════════════════════════════════════════
static void testEventCount()
{
    std::cout << "\n=== Test 12: EventCount ===\n";

    constexpr uint32_t kRounds = 50000;
    std::atomic<uint32_t> ping{0}, pong{0};
    comm::detail::EventCount ping_ec, pong_ec;
    std::atomic<bool> finished{false};

    std::thread other([&] {
        for (uint32_t i = 1; i <= kRounds; ++i)
        {
            ping_ec.waitUntil([&] { return ping.load(std::memory_order_acquire) >= i; });
            pong.store(i, std::memory_order_release);
            pong_ec.notifyAll();
        }
    });
    std::thread watchdog([&] {
        for (int i = 0; i < 300 && !finished.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        if (!finished.load())
        {
            std::cout << "  [FAIL] EventCount: ping-pong stuck at " << ping.load() << "/" << pong.load() << "\n";
            std::_Exit(2);
        }
    });

    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 1; i <= kRounds; ++i)
    {
        ping.store(i, std::memory_order_release);
        ping_ec.notifyAll();
        pong_ec.waitUntil([&] { return pong.load(std::memory_order_acquire) >= i; });
    }
    finished.store(true);
    other.join();
    watchdog.join();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::string detail = std::to_string(kRounds) + " round trips in " + std::to_string(s) + " s";
    check(pong.load() == kRounds, "ping-pong through two EventCounts, no wake lost", detail.c_str());

    // A timed wait that nobody ends ends by itself.
    comm::detail::EventCount quiet;
    const auto w0 = std::chrono::steady_clock::now();
    const bool met = quiet.waitUntilFor([] { return false; }, std::chrono::milliseconds{20});
    const auto waited = std::chrono::steady_clock::now() - w0;
    check(!met && waited >= std::chrono::milliseconds{19} && waited < std::chrono::seconds{2},
          "waitUntilFor() gives up after its timeout");
}

// ═══════════════════════════════════════════════════════════════
// Test 13: Gate
//   Shut: nobody new gets through, waitEmpty() returns once those
//   through have left.  Open: enter() waiting for it goes on.
// ═══════════════════════════════════════════════════════════════
static void testGate()
{
    std::cout << "\n=== Test 13: Gate ===\n";

    comm::detail::Gate gate;
    comm::detail::Gate::Count count{0};

    std::atomic<bool> release{false};
    std::atomic<bool> inside{false};
    std::thread passer([&] {
        comm::detail::Gate::Pass pass(gate, count);
        inside.store(static_cast<bool>(pass));
        while (!release.load())
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    while (!inside.load())
        std::this_thread::yield();

    gate.shut();
    {
        comm::detail::Gate::Pass late(gate, count);
        check(!late, "a shut gate lets nobody new through");
    }

    std::atomic<bool> drained{false};
    std::thread closer([&] {
        gate.waitEmpty(count);
        drained.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    check(!drained.load(), "waitEmpty() waits while one is through");
    release.store(true);
    passer.join();
    closer.join();
    check(drained.load() && count.load() == 0, "waitEmpty() returns when the last one leaves");

    // enter() waits for the gate to open.
    std::atomic<bool> entered{false};
    std::thread waiter([&] {
        gate.enter(count);
        entered.store(true);
        gate.leave(count);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    check(!entered.load(), "enter() waits while the gate is shut");
    gate.open();
    waiter.join();
    check(entered.load(), "enter() goes on once the gate opens");

    // Many passers and a closer: after waitEmpty() nobody is inside.
    gate.shut();
    gate.open();
    std::atomic<bool> stop{false};
    std::atomic<int> violations{0};
    std::atomic<bool> closed_and_empty{false};
    std::vector<std::thread> passers;
    for (int t = 0; t < 4; ++t)
        passers.emplace_back([&] {
            while (!stop.load())
            {
                comm::detail::Gate::Pass pass(gate, count);
                if (pass && closed_and_empty.load())
                    violations.fetch_add(1);
            }
        });
    for (int round = 0; round < 200; ++round)
    {
        gate.shut();
        gate.waitEmpty(count);
        closed_and_empty.store(true);
        std::this_thread::yield();
        closed_and_empty.store(false);
        gate.open();
    }
    stop.store(true);
    for (auto& t : passers)
        t.join();
    check(violations.load() == 0, "200 shut / drain / open rounds under 4 passers: nobody inside a drained gate");
}

// ═══════════════════════════════════════════════════════════════
// Test 14: spinOnce()
//   Returns after its timeout when there is nothing; runs a message
//   as soon as it comes, not at the end of the timeout.
// ═══════════════════════════════════════════════════════════════
static void testSpinOnce()
{
    std::cout << "\n=== Test 14: spinOnce() ===\n";

    comm::Domain domain(114);
    comm::Node node("once", domain, intraOpts());
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("/once", [&](const int&) { got.fetch_add(1); });
    auto pub = node.createPublisher<int>("/once");

    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    exec.spinSome(); // addNode() queues each subscriber once, messages or not

    const auto t0 = std::chrono::steady_clock::now();
    exec.spinOnce(std::chrono::milliseconds{30});
    const auto idle = std::chrono::steady_clock::now() - t0;
    check(got.load() == 0 && idle >= std::chrono::milliseconds{25} && idle < std::chrono::seconds{2},
          "with nothing to do it waits its timeout");

    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        pub->publish(7);
    });
    const auto t1 = std::chrono::steady_clock::now();
    exec.spinOnce(std::chrono::seconds{5});
    const auto busy = std::chrono::steady_clock::now() - t1;
    later.join();
    check(got.load() == 1 && busy < std::chrono::seconds{2}, "a message that comes ends the wait and is run");

    exec.removeNode(node);
    node.stop();
}

// Ends the run when a test hangs: what it checks would otherwise never return.
class Watchdog
{
public:
    Watchdog(std::string what, std::chrono::seconds limit)
        : what_(std::move(what)), thread_([this, limit] {
              std::unique_lock<std::mutex> lock(mutex_);
              if (!cv_.wait_for(lock, limit, [this] { return done_; }))
              {
                  std::cout << "  [FAIL] " << what_ << ": stuck" << std::endl;
                  std::_Exit(2);
              }
          })
    {
    }
    ~Watchdog()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

private:
    std::string             what_;
    std::mutex              mutex_;
    std::condition_variable cv_;
    bool                    done_ = false;
    std::thread             thread_; // last: it uses the others
};

template <typename Pred>
static bool waitFor(Pred pred, std::chrono::milliseconds limit = std::chrono::milliseconds{5000})
{
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!pred())
    {
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

// ═══════════════════════════════════════════════════════════════
// Test 15: stop() before spin() has begun
//   A stop() meant for a spin() on another thread may come before
//   that thread got into spin(): it is not lost.  Each stop() is
//   taken by one spin(); the next one runs until its own.
// ═══════════════════════════════════════════════════════════════
template <typename Exec>
static void stopBeforeSpin(const std::string& label, size_t domain_id)
{
    comm::Domain domain(domain_id);
    comm::Node node("stopfirst", domain, intraOpts());
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("/stopfirst", [&](const int&) { got.fetch_add(1); });
    auto pub = node.createPublisher<int>("/stopfirst");

    Exec exec;
    exec.addNode(node);
    Watchdog dog(label + " stop() before spin()", std::chrono::seconds{20});

    constexpr int kRounds = 200;
    int returned = 0;
    for (int i = 0; i < kRounds; ++i)
    {
        std::thread t([&] { exec.spin(); });
        exec.stop(); // t may or may not be in spin() yet
        t.join();
        ++returned;
    }
    check(returned == kRounds, (label + ": spin() returns for a stop() that came before it began").c_str(),
          (std::to_string(kRounds) + " rounds").c_str());

    std::thread t([&] { exec.spin(); });
    pub->publish(1);
    const bool ran = waitFor([&] { return got.load() == 1; });
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    pub->publish(2);
    const bool still = waitFor([&] { return got.load() == 2; });
    exec.stop();
    t.join();
    check(ran && still, (label + ": the spin() after them runs until its own stop()").c_str());

    // A stop() with nobody spinning is for the next spin(); start() begins afresh.
    exec.stop();
    exec.start();
    pub->publish(3);
    check(waitFor([&] { return got.load() == 3; }), (label + ": start() after a stop() runs").c_str());
    exec.stop();
    exec.join();

    exec.removeNode(node);
    node.stop();
}

static void testStopBeforeSpin()
{
    std::cout << "\n=== Test 15: stop() before spin() has begun ===\n";
    stopBeforeSpin<comm::SingleThreadedExecutor>("SingleThreaded", 115);
    stopBeforeSpin<comm::MultiThreadedExecutor>("MultiThreaded", 115);
    stopBeforeSpin<comm::SeqOrderedExecutor>("SeqOrdered", 115);
    stopBeforeSpin<comm::TimeOrderedExecutor>("TimeOrdered", 115);
}

// ═══════════════════════════════════════════════════════════════
// Test 16: One thread at a time
//   While a thread is in spin(), spinSome() and spinOnce() from
//   another thread run nothing (spinOnce() waits its timeout instead
//   of returning at once), and a callback that calls them on its own
//   executor is not re-entered.
// ═══════════════════════════════════════════════════════════════
template <typename Exec>
static void oneThreadAtATime(const std::string& label, size_t domain_id)
{
    comm::Domain domain(domain_id);
    comm::Node node("onethread", domain, intraOpts());

    Exec exec;
    std::atomic<int> got{0}, inside{0}, overlap{0}, on_main{0};
    std::atomic<long long> nested_ns{0};
    const auto main_id = std::this_thread::get_id();
    auto sub = node.createSubscriber<int>("/onethread", [&](const int& v) {
        if (inside.fetch_add(1) != 0)
            overlap.fetch_add(1);
        if (std::this_thread::get_id() == main_id)
            on_main.fetch_add(1);
        if (v == 0)
        {
            // From its own callback: returns at once, runs nothing.
            const auto t0 = std::chrono::steady_clock::now();
            exec.spinSome();
            exec.spinOnce(std::chrono::milliseconds{200});
            nested_ns.store((std::chrono::steady_clock::now() - t0).count());
        }
        got.fetch_add(1);
        inside.fetch_sub(1);
    });
    auto pub = node.createPublisher<int>("/onethread");
    exec.addNode(node);
    Watchdog dog(label + " one thread at a time", std::chrono::seconds{20});

    std::thread spinner([&] { exec.spin(); });
    for (int i = 0; i < 4; ++i)
        pub->publish(0);
    const bool first = waitFor([&] { return got.load() == 4; });

    std::atomic<bool> publishing{true};
    std::thread feeder([&] {
        for (int i = 1; publishing.load(); ++i)
        {
            pub->publish(i);
            std::this_thread::sleep_for(std::chrono::microseconds{50});
        }
    });
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i)
    {
        exec.spinSome();
        exec.spinOnce(std::chrono::milliseconds{5});
    }
    const auto waited = std::chrono::steady_clock::now() - t0;
    publishing.store(false);
    feeder.join();
    exec.stop();
    spinner.join();

    check(first, (label + ": the spinning thread runs the callbacks").c_str());
    check(on_main.load() == 0, (label + ": spinSome() / spinOnce() from another thread run nothing").c_str(),
          (std::to_string(on_main.load()) + " callbacks on the other thread").c_str());
    check(waited >= std::chrono::milliseconds{80},
          (label + ": spinOnce() waits its timeout for the other thread, not returning at once").c_str(),
          (std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()) + " ms for 20 x 5 ms")
              .c_str());
    check(overlap.load() == 0, (label + ": no callback ran while another was running").c_str());
    check(nested_ns.load() < 50'000'000,
          (label + ": spinSome() / spinOnce(200ms) from its own callback return at once").c_str(),
          (std::to_string(nested_ns.load() / 1000) + " us").c_str());

    exec.removeNode(node);
    node.stop();
}

static void testOneThreadAtATime()
{
    std::cout << "\n=== Test 16: One thread at a time ===\n";
    oneThreadAtATime<comm::SingleThreadedExecutor>("SingleThreaded", 116);
    oneThreadAtATime<comm::MultiThreadedExecutor>("MultiThreaded", 116);
    oneThreadAtATime<comm::SeqOrderedExecutor>("SeqOrdered", 116);
    oneThreadAtATime<comm::TimeOrderedExecutor>("TimeOrdered", 116);
}

// ═══════════════════════════════════════════════════════════════
// Test 17: spinSome() / spinOnce() under overload
//   Publishers that never let up: the subscriber's queue never runs
//   empty (they hold off only while 200 000 ahead).  spinSome() and spinOnce() still return, another
//   subscriber is still served, and removeNode() from another thread
//   still gets its turn.
// ═══════════════════════════════════════════════════════════════
template <typename Exec>
static void spinSomeUnderOverload(const std::string& label, size_t domain_id)
{
    comm::Domain domain(domain_id);
    comm::Node node("overload", domain, intraOpts());

    std::atomic<int> flooded{0}, quiet{0};
    auto busy = node.createSubscriber<int>("/overload/busy", [&](const int&) { flooded.fetch_add(1); });
    auto calm = node.createSubscriber<int>("/overload/calm", [&](const int&) { quiet.fetch_add(1); });
    auto calm_pub = node.createPublisher<int>("/overload/calm");

    Exec exec;
    exec.addNode(node);
    Watchdog dog(label + " spinSome() under overload", std::chrono::seconds{120});

    // A queue that never runs empty, and does not grow without end: the
    // publishers hold off while they are far enough ahead.  (Not KeepLast:
    // trimming makes each publisher a consumer of the queue as well.)
    constexpr long long kBacklog = 200000;
    std::atomic<bool> publishing{true};
    std::atomic<long long> sent{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 2; ++t)
    {
        threads.emplace_back([&] {
            auto pub = node.createPublisher<int>("/overload/busy");
            for (int i = 0; publishing.load(); ++i)
            {
                if (sent.load(std::memory_order_relaxed) - flooded.load(std::memory_order_relaxed) > kBacklog)
                {
                    std::this_thread::yield();
                    continue;
                }
                pub->publish(i);
                sent.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50}); // a long queue by now

    // Each call returns, though there is always more.
    bool calm_served = false;
    std::chrono::nanoseconds longest{0};
    for (int i = 0; i < 50; ++i)
    {
        if (i == 10)
            calm_pub->publish(1);
        const auto t0 = std::chrono::steady_clock::now();
        exec.spinSome();
        exec.spinOnce(std::chrono::milliseconds{1});
        longest = std::max<std::chrono::nanoseconds>(longest, std::chrono::steady_clock::now() - t0);
        calm_served = calm_served || quiet.load() == 1;
    }
    check(true, (label + ": spinSome() / spinOnce() return while the publishers keep going").c_str(),
          ("longest pair " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(longest).count()) +
           " ms").c_str());
    // In sequence order it comes after every message numbered before it:
    // the executor works through those first, the flood going on.
    const auto c0 = std::chrono::steady_clock::now();
    while (!calm_served && std::chrono::steady_clock::now() - c0 < std::chrono::seconds{10})
    {
        exec.spinSome();
        calm_served = quiet.load() == 1;
    }
    check(calm_served, (label + ": another subscriber is served meanwhile").c_str());

    // removeNode() from another thread while this one keeps calling spinSome().
    std::atomic<bool> removed{false};
    const auto r0 = std::chrono::steady_clock::now();
    std::thread remover([&] {
        exec.removeNode(node);
        removed.store(true);
    });
    long long calls = 0;
    while (!removed.load() && std::chrono::steady_clock::now() - r0 < std::chrono::seconds{10})
    {
        exec.spinSome();
        ++calls;
    }
    const bool served = removed.load(); // while this thread was still at it
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - r0);

    publishing.store(false);
    for (auto& thread : threads)
        thread.join();
    remover.join();
    check(served, (label + ": removeNode() from another thread returns between two spinSome() calls").c_str(),
          (std::to_string(took.count()) + " ms, " + std::to_string(calls) + " calls").c_str());
    check(flooded.load() > 0, (label + ": the flooded subscriber was being served").c_str());

    node.stop();
}

static void testSpinSomeUnderOverload()
{
    std::cout << "\n=== Test 17: spinSome() / spinOnce() under overload ===\n";
    spinSomeUnderOverload<comm::SingleThreadedExecutor>("SingleThreaded", 117);
    spinSomeUnderOverload<comm::MultiThreadedExecutor>("MultiThreaded", 117);
    spinSomeUnderOverload<comm::SeqOrderedExecutor>("SeqOrdered", 117);
    spinSomeUnderOverload<comm::TimeOrderedExecutor>("TimeOrdered", 117);
}

// ═══════════════════════════════════════════════════════════════
// Test 18: Two executors asking each other at once
//   A callback of each removes a node of the other executor, both
//   at the same moment.  Each waits for the other executor's
//   thread — which is in a callback waiting for it: they must
//   serve each other meanwhile.
// ═══════════════════════════════════════════════════════════════
static void testExecutorsAskEachOther()
{
    std::cout << "\n=== Test 18: Two executors asking each other at once ===\n";
    Watchdog dog("two executors asking each other", std::chrono::seconds{20});

    comm::Domain domain(118);
    comm::Node node_a("ask_a", domain, intraOpts()), node_b("ask_b", domain, intraOpts());
    comm::Node lent_a("ask_lent_a", domain, intraOpts()), lent_b("ask_lent_b", domain, intraOpts());
    // The nodes given away need subscribers: removing them is what waits.
    auto keep_a = lent_a.createSubscriber<int>("/ask/lent_a", [](const int&) {});
    auto keep_b = lent_b.createSubscriber<int>("/ask/lent_b", [](const int&) {});

    comm::SingleThreadedExecutor exec_a, exec_b;
    exec_a.addNode(node_a);
    exec_a.addNode(lent_a);
    exec_b.addNode(node_b);
    exec_b.addNode(lent_b);

    std::atomic<int>  inside{0};
    std::atomic<bool> a_done{false}, b_done{false};
    auto both_inside = [&] {
        inside.fetch_add(1);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (inside.load() < 2 && std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
    };
    auto sub_a = node_a.createSubscriber<int>("/ask/a", [&](const int&) {
        both_inside();
        exec_b.removeNode(lent_b);
        a_done.store(true);
    });
    auto sub_b = node_b.createSubscriber<int>("/ask/b", [&](const int&) {
        both_inside();
        exec_a.removeNode(lent_a);
        b_done.store(true);
    });
    auto pub_a = node_a.createPublisher<int>("/ask/a");
    auto pub_b = node_b.createPublisher<int>("/ask/b");

    exec_a.start();
    exec_b.start();
    pub_a->publish(1);
    pub_b->publish(1);
    const bool done = waitFor([&] { return a_done.load() && b_done.load(); });
    exec_a.stop();
    exec_b.stop();
    exec_a.join();
    exec_b.join();

    check(inside.load() == 2, "both callbacks were inside at once");
    check(done, "each removed the other's node: neither waited for ever");
}

// ═══════════════════════════════════════════════════════════════
// Test 19: MultiThreaded, more ready than a bounded pool queue holds
//   200 Reentrant subscribers ready at once; the first two callbacks
//   stop a subscriber each, which waits for the executor's thread.
//   That thread must not be stuck handing the rest to the pool.
// ═══════════════════════════════════════════════════════════════
static void testPoolHandOverNeverBlocks()
{
    std::cout << "\n=== Test 19: MultiThreaded with many ready at once, workers waiting for it ===\n";
    Watchdog dog("MultiThreaded hand-over", std::chrono::seconds{30});

    comm::Domain domain(119);
    comm::Node node("handover", domain, intraOpts());
    comm::CallbackGroup group(node, comm::CallbackGroupType::Reentrant);

    std::vector<std::shared_ptr<comm::Subscriber<int>>> victims;
    for (int i = 0; i < 2; ++i)
        victims.push_back(node.createSubscriber<int>("/handover/victim" + std::to_string(i), [](const int&) {}, group));

    constexpr int kSubs = 200;
    std::atomic<int> got{0}, turn{0};
    std::vector<std::shared_ptr<comm::Subscriber<int>>> subs;
    std::vector<std::shared_ptr<comm::Publisher<int>>> pubs;
    for (int i = 0; i < kSubs; ++i)
    {
        const std::string topic = "/handover/" + std::to_string(i);
        subs.push_back(node.createSubscriber<int>(topic, [&](const int&) {
            const int n = turn.fetch_add(1);
            if (n < 2)
            {
                // Long enough for the executor's thread to try handing over the rest.
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
                victims[static_cast<size_t>(n)]->stop();
            }
            got.fetch_add(1);
        }, group));
        pubs.push_back(node.createPublisher<int>(topic));
    }
    for (auto& pub : pubs)
        pub->publish(1); // all ready before the executor starts

    comm::MultiThreadedExecutor exec(2);
    exec.addNode(node);
    exec.start();
    const bool all = waitFor([&] { return got.load() == kSubs; });
    exec.stop();
    exec.join();

    check(all, "every callback ran", (std::to_string(got.load()) + "/" + std::to_string(kSubs)).c_str());
    exec.removeNode(node);
}

// ═══════════════════════════════════════════════════════════════
// Test 20: spin(node), as rclcpp::spin(node)
//   Each call runs an executor of its own: two threads spinning two
//   nodes both deliver.  Stopping the node ends its spin(node), and
//   only that one (rclcpp::spin returns when the context shuts down).
// ═══════════════════════════════════════════════════════════════
static void testSpinNode()
{
    std::cout << "\n=== Test 20: spin(node) on two threads; stopping a node ends its spin ===\n";

    comm::Domain domain(120);
    comm::Node a("free_a", domain, intraOpts());
    comm::Node b("free_b", domain, intraOpts());
    std::atomic<int> got_a{0}, got_b{0};
    auto sub_a = a.createSubscriber<int>("/free/a", [&](const int&) { got_a.fetch_add(1); });
    auto sub_b = b.createSubscriber<int>("/free/b", [&](const int&) { got_b.fetch_add(1); });
    auto pub_a = a.createPublisher<int>("/free/a");
    auto pub_b = b.createPublisher<int>("/free/b");

    std::atomic<bool> a_back{false}, b_back{false};
    std::thread ta([&] { comm::spin(a); a_back = true; });
    std::thread tb([&] { comm::spin(b); b_back = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    pub_a->publish(1);
    pub_b->publish(2);
    const bool both = waitFor([&] { return got_a.load() == 1 && got_b.load() == 1; }, std::chrono::milliseconds{2000});
    check(both, "two threads spinning two nodes both deliver",
          ("a " + std::to_string(got_a.load()) + ", b " + std::to_string(got_b.load())).c_str());

    a.stop();
    const bool a_ended = waitFor([&] { return a_back.load(); }, std::chrono::milliseconds{2000});
    check(a_ended && !b_back.load(), "stopping a node ends its spin(node), not the other's");
    b.stop();
    const bool b_ended = waitFor([&] { return b_back.load(); }, std::chrono::milliseconds{2000});
    check(b_ended, "and the other's when its node stops");

    // A node stopped before spin(node): it returns at once.
    std::atomic<bool> c_back{false};
    std::thread tc([&] { comm::spin(a); c_back = true; });
    check(waitFor([&] { return c_back.load(); }, std::chrono::milliseconds{2000}), "spin() of a stopped node returns");

    if (!a_ended || !b_ended || !c_back.load())
    {
        std::cout << "  (threads still in spin(): ending the run)" << std::endl;
        std::_Exit(1);
    }
    ta.join();
    tb.join();
    tc.join();

    // Again and again: node.stop() ends the spin, whose executor then goes
    // while stop() is still handing the node's subscribers back to it (it
    // used to be freed under them).
    int delivered = 0;
    for (int round = 0; round < 200; ++round)
    {
        comm::Node n("free_again", domain, intraOpts());
        std::atomic<int> got{0};
        std::vector<std::shared_ptr<comm::Subscriber<int>>> subs;
        for (int i = 0; i < 4; ++i)
            subs.push_back(n.createSubscriber<int>("/free/again", [&](const int&) { got.fetch_add(1); }));
        auto pub = n.createPublisher<int>("/free/again");
        std::thread t([&] { comm::spin(n); });
        pub->publish(1);
        waitFor([&] { return got.load() == 4; }, std::chrono::milliseconds{1000});
        delivered += got.load();
        n.stop();
        t.join();
    }
    check(delivered == 800, "200 times spin(node), then node.stop() while it spins", std::to_string(delivered).c_str());
}

// ═══════════════════════════════════════════════════════════════
// Test 21: spinOnce() / spinSome() / spinAll(), as in rclcpp
//   spinOnce(): at most one callback.  spinSome(): the work that is
//   ready when it is called, nothing that comes meanwhile.  spinAll():
//   again and again until nothing is ready.
// ═══════════════════════════════════════════════════════════════
template <typename Exec>
static void spinAmounts(const std::string& label, size_t domain_id)
{
    comm::Domain domain(domain_id);
    comm::Node node("amounts_" + label, domain, intraOpts());
    Exec exec;
    exec.addNode(node);

    std::atomic<int> got{0};
    std::shared_ptr<comm::Publisher<int>> pub = node.createPublisher<int>("/amounts");
    // Each of the first messages publishes one more: work that comes while a call runs.
    auto sub = node.createSubscriber<int>("/amounts", [&](const int& v) {
        got.fetch_add(1);
        if (v < 10)
            pub->publish(v + 10);
    });

    for (int i = 0; i < 5; ++i)
        pub->publish(i);
    exec.spinOnce(std::chrono::milliseconds{200});
    check(got.load() == 1, (label + ": spinOnce() runs one callback").c_str(), std::to_string(got.load()).c_str());

    exec.spinSome(); // the other four first ones, and the one the first published
    check(got.load() == 6, (label + ": spinSome() runs what was ready when it was called").c_str(),
          std::to_string(got.load()).c_str());
#ifndef LUX_TEST_OLD_API
    exec.spinAll(std::chrono::seconds{1}); // the four those published
    check(got.load() == 10, (label + ": spinAll() goes on until nothing is ready").c_str(),
          std::to_string(got.load()).c_str());
#endif
    exec.removeNode(node);
}

static void testSpinAmounts()
{
    std::cout << "\n=== Test 21: spinOnce() one callback, spinSome() what is ready, spinAll() until none ===\n";
    spinAmounts<comm::SingleThreadedExecutor>("Single", 121);
    spinAmounts<comm::MultiThreadedExecutor>("Multi", 121);
    spinAmounts<comm::SeqOrderedExecutor>("SeqOrdered", 121);
    spinAmounts<comm::TimeOrderedExecutor>("TimeOrdered", 121);
}

// ═══════════════════════════════════════════════════════════════
// Test 22: MultiThreaded and callback groups, as in rclcpp
//   A MutuallyExclusive group runs one callback at a time, on any
//   worker; two such groups run at once.  A Reentrant group runs its
//   callbacks at once, the same subscriber's included.
// ═══════════════════════════════════════════════════════════════
static void testMultiThreadedGroups()
{
    std::cout << "\n=== Test 22: MultiThreaded runs groups at once, and Reentrant callbacks at once ===\n";
    Watchdog dog("MultiThreaded groups", std::chrono::seconds{30});

    comm::Domain domain(122);
    comm::Node n1("groups_1", domain, intraOpts());
    comm::Node n2("groups_2", domain, intraOpts());
    comm::CallbackGroup reentrant(n1, comm::CallbackGroupType::Reentrant);

    struct Count
    {
        std::atomic<int> inside{0}, most{0}, done{0};
        void enter()
        {
            const int now = inside.fetch_add(1) + 1;
            int seen = most.load();
            while (now > seen && !most.compare_exchange_weak(seen, now)) {}
        }
        void leave() { inside.fetch_sub(1); done.fetch_add(1); }
    };
    Count all, group1, same;
    auto slow = [&](Count& mine) {
        return [&](const int&) {
            all.enter();
            mine.enter();
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            mine.leave();
            all.leave();
        };
    };
    // Two subscribers in n1's default group, one in n2's, one in a Reentrant group.
    auto s1a = n1.createSubscriber<int>("/groups/1a", slow(group1));
    auto s1b = n1.createSubscriber<int>("/groups/1b", slow(group1));
    Count other;
    auto s2  = n2.createSubscriber<int>("/groups/2", slow(other));
    auto sr  = n1.createSubscriber<int>("/groups/r", slow(same), reentrant);
    auto p1a = n1.createPublisher<int>("/groups/1a");
    auto p1b = n1.createPublisher<int>("/groups/1b");
    auto p2  = n2.createPublisher<int>("/groups/2");
    auto pr  = n1.createPublisher<int>("/groups/r");

    comm::MultiThreadedExecutor exec(8);
    exec.addNode(n1);
    exec.addNode(n2);
    p1a->publish(1);
    p1b->publish(1);
    p2->publish(1);
    for (int i = 0; i < 4; ++i)
        pr->publish(i);
    exec.start();
    const bool done = waitFor([&] { return all.done.load() == 7; });
    exec.stop();
    exec.join();

    check(done, "every callback ran", std::to_string(all.done.load()).c_str());
    check(group1.most.load() == 1, "a MutuallyExclusive group runs one callback at a time",
          std::to_string(group1.most.load()).c_str());
    check(all.most.load() >= 3, "different groups run at once", std::to_string(all.most.load()).c_str());
    check(same.most.load() >= 2, "a Reentrant subscriber's callbacks run at once",
          std::to_string(same.most.load()).c_str());
    exec.removeNode(n1);
    exec.removeNode(n2);
}

int main()
{
    std::cout << "═══════════════════════════════════════════════════════════\n"
              << "  Executor Feature Tests\n"
              << "═══════════════════════════════════════════════════════════\n";

    testCrossExecutor();
    testExecutorLifecycle();
    testSpinSomeVsSpin();
    testCallbackGroupMixing();
    testChainTopology();
    testEmptySpinSome();
    testMultiNodeSingleExecutor();
    testAllExecutorCorrectness();
    testCrossExecutorSeqTime();
    testStopFromCallback();
    testWakeupAtSpinBoundary();
    testEventCount();
    testGate();
    testSpinOnce();
    testStopBeforeSpin();
    testOneThreadAtATime();
    testSpinSomeUnderOverload();
    testExecutorsAskEachOther();
    testPoolHandOverNeverBlocks();
    testSpinNode();
    testSpinAmounts();
    testMultiThreadedGroups();

    std::cout << "\n═══════════════════════════════════════════════════════════\n"
              << "  Results: " << g_pass << " passed, " << g_fail << " failed\n"
              << "═══════════════════════════════════════════════════════════\n";

    return g_fail > 0 ? 1 : 0;
}
