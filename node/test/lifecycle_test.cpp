/**
 * @file lifecycle_test.cpp
 * @brief Taking things apart while they run: stopping subscribers, removing
 *        and destroying nodes, destroying executors — with an executor
 *        spinning and publishers publishing at the time.
 *
 * Tests:
 *  1. stop() stops delivery (queued before, published after)
 *  2. Messages published before the node joins an executor
 *  3. stop() from another thread while the executor spins (every executor)
 *  4. stop() waits for the callback that is running
 *  5. stop() from the subscriber's own callback (every executor)
 *  6. removeNode() hands a node over to another executor
 *  7. A node destroyed while its executor spins
 *  8. An executor destroyed before its node, with a publisher still running
 *  9. A subscriber handle that outlives its node
 * 10. A publisher handle that outlives its node
 * 11. Node::stop() takes the node's publishers out of service
 * 12. A node destroyed while another thread publishes through its publishers
 * 13. A topic used again after every endpoint of it is gone
 * 14. Publisher::stop() by hand, also while another thread publishes
 * 15. Subscriber::stop() from two threads at once
 * 16. Handles dropped on one thread while their node is destroyed on another
 * 17. Dropping the handle unsubscribes, and destroys the endpoint
 * 18. Handles dropped while the executor spins and a publisher publishes (every executor)
 * 19. A handle dropped inside another subscriber's callback while the node changes executor
 * 20. A callback group created after its node joined an executor
 * 21. Subscribers come and go while several threads publish through one publisher
 * 22. stop() while publishers outpace the executor (every executor)
 * 23. An executor destroyed while a thread is still in spin() (every executor)
 * 24. start(): the executor runs on a thread of its own (every executor)
 * 25. Executor::stop() from a callback (every executor, and from a pool thread)
 * 26. ScopedNode
 * 27. start() when the first callback stops the executor again (every executor)
 * 28. Publisher::subscriberCount(), in this process and in others
 * 29. A callback takes the message by reference or by pointer, whatever its type (two executors)
 * 30. An executor destroyed while its node's publishers drop numbered messages for it (every executor)
 * 31. Domain::shutdown(): spin(node) and an executor's spin() return; another domain carries on
 * 32. A node created in a domain that was shut down is stopped, and says so
 * 33. Domain::shutdown() from a subscriber's callback
 * 34. shutdown(): every domain of the process (last: there is no undoing it)
 *
 * Usage: lifecycle_test            run everything
 *        lifecycle_test <n>        run test n only
 */
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <lux/communication/Node.hpp>
#include <lux/communication/Diagnostics.hpp>
#include <lux/communication/CallbackGroup.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/executor/MultiThreadedExecutor.hpp>
#include <lux/communication/executor/SeqOrderedExecutor.hpp>
#include <lux/communication/executor/TimeOrderedExecutor.hpp>

namespace comm = lux::communication;
using namespace std::chrono_literals;

static int tests_passed = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) \
    do { \
        if (cond) { ++tests_passed; } \
        else { ++tests_failed; std::cerr << "  FAIL: " << msg << "\n"; } \
    } while (0)

namespace
{
    template <typename Pred>
    bool waitFor(Pred pred, std::chrono::milliseconds timeout = 3000ms)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(200us);
        return pred();
    }

    comm::NodeOptions processOnly()
    {
        comm::NodeOptions opts;
        opts.reach = comm::Reach::Process;
        return opts;
    }

    /// "OK" unless a check has failed since @p failed_before was taken.
    const char* verdict(int failed_before)
    {
        return tests_failed == failed_before ? "OK" : "FAILED";
    }

    /// Spins an executor on a thread of its own until destroyed.
    template <typename Exec>
    class Spinning
    {
    public:
        explicit Spinning(Exec& exec) : exec_(exec), thread_([&exec] { exec.spin(); })
        {
            std::this_thread::sleep_for(10ms); // let it get into spin() before anyone calls stop()
        }
        ~Spinning() { finish(); }

        void finish()
        {
            if (!thread_.joinable())
                return;
            exec_.stop();
            thread_.join();
        }

        std::thread::id threadId() const { return thread_.get_id(); }

    private:
        Exec&       exec_;
        std::thread thread_;
    };

    /// Publishes to a set of publishers from a thread of its own, at a pace an
    /// executor keeps up with, until stopped.  Every publisher gets 0, 1, 2 ...
    class Feeder
    {
    public:
        explicit Feeder(std::vector<std::shared_ptr<comm::Publisher<int>>> pubs)
            : pubs_(std::move(pubs)), thread_([this] { run(); })
        {
        }
        ~Feeder() { finish(); }

        /// Stop publishing; returns how many rounds went out.
        int finish()
        {
            running_.store(false);
            if (thread_.joinable())
                thread_.join();
            return sent_.load();
        }

        int sent() const { return sent_.load(); }

    private:
        void run()
        {
            while (running_.load())
            {
                const int i = sent_.load();
                for (auto& pub : pubs_)
                    pub->publish(i);
                sent_.store(i + 1);
                if ((i & 15) == 15)
                    std::this_thread::sleep_for(100us);
            }
        }

        std::vector<std::shared_ptr<comm::Publisher<int>>> pubs_;
        std::atomic<bool> running_{true};
        std::atomic<int>  sent_{0};
        std::thread       thread_;
    };

    /// A node whose memory is overwritten the moment it is destroyed, so that
    /// whoever still reaches for it afterwards does not get away with it.
    class DoomedNode
    {
    public:
        DoomedNode(const std::string& name, comm::Domain& domain, const comm::NodeOptions& opts)
            : node_(new (memory_) comm::Node(name, domain, opts))
        {
        }
        ~DoomedNode() { destroy(); }

        DoomedNode(const DoomedNode&)            = delete;
        DoomedNode& operator=(const DoomedNode&) = delete;

        void destroy()
        {
            if (!node_)
                return;
            node_->~Node();
            node_ = nullptr;
            std::memset(memory_, 0xDD, sizeof(memory_));
        }

        comm::Node* operator->() { return node_; }
        comm::Node* get() { return node_; }

    private:
        alignas(comm::Node) unsigned char memory_[sizeof(comm::Node)];
        comm::Node* node_;
    };

    /// Records what one subscriber got; complete and in order when it is 0..n-1.
    struct Received
    {
        std::vector<int> values; ///< written by the executor thread only
        std::atomic<int> count{0};

        void operator()(const int& v)
        {
            values.push_back(v);
            count.fetch_add(1);
        }

        bool inOrder(int expected) const
        {
            if (values.size() != static_cast<size_t>(expected))
                return false;
            for (int i = 0; i < expected; ++i)
                if (values[static_cast<size_t>(i)] != i)
                    return false;
            return true;
        }
    };
}

// ─── Test 1 ───────────────────────────────────────────────────────────────

static void testStopStopsDelivery()
{
    std::cout << "[1] stop() stops delivery ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(701);
    comm::Node node("life_stop", domain, processOnly());

    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/stop", [&](const int&) { got.fetch_add(1); });
    auto pub = node.createPublisher<int>("life/stop");

    comm::SingleThreadedExecutor exec;
    exec.addNode(node);

    for (int i = 0; i < 10; ++i) // queued: nobody is spinning yet
        pub->publish(i);
    sub->stop();
    for (int i = 0; i < 10; ++i) // published to a stopped subscriber
        pub->publish(i);

    {
        Spinning spin(exec);
        std::this_thread::sleep_for(100ms);
    }

    CHECK(got.load() == 0, "nothing is delivered after stop() (got " + std::to_string(got.load()) + ")");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 2 ───────────────────────────────────────────────────────────────

template <typename Exec>
static void publishedBeforeAddNode(const char* label, int domain_id)
{
    comm::Domain domain(domain_id);
    comm::Node node("life_early", domain, processOnly());

    Received got;
    auto sub = node.createSubscriber<int>("life/early", std::ref(got));
    auto pub = node.createPublisher<int>("life/early");

    for (int i = 0; i < 10; ++i) // the node has no executor yet
        pub->publish(i);

    Exec exec;
    exec.addNode(node);
    Spinning spin(exec);

    const bool early = waitFor([&] { return got.count.load() == 10; }, 1000ms);
    for (int i = 10; i < 15; ++i)
        pub->publish(i);
    const bool later = waitFor([&] { return got.count.load() == 15; }, 1000ms);
    spin.finish();

    CHECK(early, std::string(label) + ": what was published before addNode() is delivered (" +
                 std::to_string(got.count.load()) + " of 10)");
    CHECK(later, std::string(label) + ": and so is what comes after (" +
                 std::to_string(got.count.load()) + " of 15)");
    CHECK(got.inOrder(15), std::string(label) + ": in order");
}

static void testPublishedBeforeAddNode()
{
    std::cout << "[2] published before addNode() ... " << std::flush;
    const int failed_before = tests_failed;
    publishedBeforeAddNode<comm::SingleThreadedExecutor>("single", 702);
    publishedBeforeAddNode<comm::SeqOrderedExecutor>("seq", 703);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 3 ───────────────────────────────────────────────────────────────

template <typename Exec>
static void stopWhileSpinning(const char* label, int domain_id, Exec& exec,
                              comm::CallbackGroupType type = comm::CallbackGroupType::MutuallyExclusive)
{
    comm::Domain domain(domain_id);
    comm::Node node("life_running", domain, processOnly());
    comm::CallbackGroup group(node, type);

    std::atomic<int> got_a{0}, got_b{0};
    auto sub_a = node.createSubscriber<int>("life/running/a", [&](const int&) { got_a.fetch_add(1); }, group);
    auto sub_b = node.createSubscriber<int>("life/running/b", [&](const int&) { got_b.fetch_add(1); }, group);
    auto pub_a = node.createPublisher<int>("life/running/a");
    auto pub_b = node.createPublisher<int>("life/running/b");

    exec.addNode(node);
    Spinning spin(exec);
    Feeder feeder({pub_a, pub_b});

    const bool flowing = waitFor([&] { return got_a.load() > 200 && got_b.load() > 200; });

    sub_a->stop();
    const int a_at_stop = got_a.load();
    const int b_at_stop = got_b.load();
    std::this_thread::sleep_for(50ms);
    const int a_later = got_a.load();
    const bool b_goes_on = waitFor([&] { return got_b.load() > b_at_stop + 200; });

    feeder.finish();
    spin.finish();
    exec.removeNode(node);

    CHECK(flowing, std::string(label) + ": messages flow before stop()");
    CHECK(a_later == a_at_stop, std::string(label) + ": no callback once stop() has returned (" +
                                std::to_string(a_later - a_at_stop) + " more)");
    CHECK(b_goes_on, std::string(label) + ": the other subscriber carries on (" +
                     std::to_string(got_b.load() - b_at_stop) + " more)");
}

static void testStopWhileSpinning()
{
    std::cout << "[3] stop() while the executor spins ... " << std::flush;
    const int failed_before = tests_failed;
    {
        comm::SingleThreadedExecutor exec;
        stopWhileSpinning("single", 710, exec);
    }
    {
        comm::MultiThreadedExecutor exec(2);
        stopWhileSpinning("multi", 711, exec);
    }
    {
        comm::MultiThreadedExecutor exec(2);
        stopWhileSpinning("multi/reentrant", 712, exec, comm::CallbackGroupType::Reentrant);
    }
    {
        comm::SeqOrderedExecutor exec;
        stopWhileSpinning("seq", 713, exec);
    }
    {
        comm::TimeOrderedExecutor exec;
        stopWhileSpinning("time/0", 714, exec);
    }
    {
        comm::TimeOrderedExecutor exec(std::chrono::milliseconds(2));
        stopWhileSpinning("time/2ms", 715, exec);
    }
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 4 ───────────────────────────────────────────────────────────────

static void testStopWaitsForCallback()
{
    std::cout << "[4] stop() waits for the running callback ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(720);
    comm::Node node("life_wait", domain, processOnly());

    std::atomic<bool> in_callback{false};
    std::atomic<int>  finished{0};
    auto sub = node.createSubscriber<int>("life/wait", [&](const int&) {
        in_callback.store(true);
        std::this_thread::sleep_for(150ms);
        in_callback.store(false);
        finished.fetch_add(1);
    });
    auto pub = node.createPublisher<int>("life/wait");

    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    Spinning spin(exec);

    pub->publish(1);
    pub->publish(2);
    const bool started = waitFor([&] { return in_callback.load(); });
    sub->stop();
    const bool still_inside = in_callback.load();
    const int  done = finished.load();
    std::this_thread::sleep_for(250ms); // room for the second message, were it still coming

    CHECK(started, "the callback started");
    CHECK(!still_inside, "stop() returned only after the callback had");
    CHECK(done == 1 && finished.load() == 1, "the message behind it is not delivered (finished " +
                                             std::to_string(finished.load()) + ")");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 5 ───────────────────────────────────────────────────────────────

template <typename Exec>
static void stopFromOwnCallback(const char* label, int domain_id, Exec& exec)
{
    comm::Domain domain(domain_id);
    comm::Node node("life_self", domain, processOnly());

    std::atomic<int> got_a{0};
    Received got_b;
    std::shared_ptr<comm::Subscriber<int>> sub_a;
    sub_a = node.createSubscriber<int>("life/self/a", [&](const int&) {
        if (got_a.fetch_add(1) + 1 == 10)
            sub_a->stop();
    });
    auto sub_b = node.createSubscriber<int>("life/self/b", std::ref(got_b));
    auto pub_a = node.createPublisher<int>("life/self/a");
    auto pub_b = node.createPublisher<int>("life/self/b");

    exec.addNode(node);
    Spinning spin(exec);

    constexpr int kRounds = 300;
    for (int i = 0; i < kRounds; ++i)
    {
        pub_a->publish(i);
        pub_b->publish(i);
        if ((i & 7) == 7)
            std::this_thread::sleep_for(200us);
    }
    // A time-ordered executor holds messages back until later ones arrive.
    Feeder flush({node.createPublisher<int>("life/self/flush")});
    auto sub_flush = node.createSubscriber<int>("life/self/flush", [](const int&) {});
    const bool b_done = waitFor([&] { return got_b.count.load() == kRounds; });

    flush.finish();
    spin.finish();
    exec.removeNode(node);

    CHECK(got_a.load() == 10, std::string(label) + ": the callback that called stop() was the last (" +
                              std::to_string(got_a.load()) + " of 10)");
    CHECK(b_done, std::string(label) + ": the other subscriber got everything (" +
                  std::to_string(got_b.count.load()) + " of " + std::to_string(kRounds) + ")");
}

static void testStopFromOwnCallback()
{
    std::cout << "[5] stop() from the subscriber's own callback ... " << std::flush;
    const int failed_before = tests_failed;
    {
        comm::SingleThreadedExecutor exec;
        stopFromOwnCallback("single", 730, exec);
    }
    {
        comm::MultiThreadedExecutor exec(2);
        stopFromOwnCallback("multi", 731, exec);
    }
    {
        comm::SeqOrderedExecutor exec;
        stopFromOwnCallback("seq", 732, exec);
    }
    {
        comm::TimeOrderedExecutor exec;
        stopFromOwnCallback("time/0", 733, exec);
    }
    {
        comm::TimeOrderedExecutor exec(std::chrono::milliseconds(2));
        stopFromOwnCallback("time/2ms", 734, exec);
    }
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 6 ───────────────────────────────────────────────────────────────

static void testRemoveNodeHandsOver()
{
    std::cout << "[6] removeNode() hands the node over ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(740);
    comm::Node node_a("life_move_a", domain, processOnly());
    comm::Node node_b("life_move_b", domain, processOnly());

    Received got_a, got_b;
    std::atomic<int> a_on_first{0};
    std::atomic<std::thread::id> first_thread{};
    auto sub_a = node_a.createSubscriber<int>("life/move/a", [&](const int& v) {
        if (std::this_thread::get_id() == first_thread.load())
            a_on_first.fetch_add(1);
        got_a(v);
    });
    auto sub_b = node_b.createSubscriber<int>("life/move/b", std::ref(got_b));
    auto pub_a = node_a.createPublisher<int>("life/move/a");
    auto pub_b = node_b.createPublisher<int>("life/move/b");

    comm::SeqOrderedExecutor first, second;
    first.addNode(node_a);
    first.addNode(node_b);

    constexpr int kQueued = 50;
    for (int i = 0; i < kQueued; ++i) // numbered by `first`, not delivered yet
    {
        pub_a->publish(i);
        pub_b->publish(i);
    }

    first.removeNode(node_a); // 'a' leaves with 50 of first's numbers

    Spinning spin_first(first);
    first_thread.store(spin_first.threadId());
    const bool b_done = waitFor([&] { return got_b.count.load() == kQueued; }, 1500ms);
    const int a_before_second = got_a.count.load();

    second.addNode(node_a);
    Spinning spin_second(second);
    for (int i = kQueued; i < kQueued + 10; ++i)
        pub_a->publish(i);
    const bool a_done = waitFor([&] { return got_a.count.load() == kQueued + 10; }, 1500ms);

    spin_first.finish();
    spin_second.finish();

    CHECK(b_done, "the executor the node left is not held up (b=" +
                  std::to_string(got_b.count.load()) + " of " + std::to_string(kQueued) + ")");
    CHECK(got_b.inOrder(kQueued), "'b' in order");
    CHECK(a_before_second == 0, "the executor the node left delivers nothing for it (" +
                                std::to_string(a_before_second) + ")");
    CHECK(a_done, "what was queued is delivered by the executor it joined (a=" +
                  std::to_string(got_a.count.load()) + " of " + std::to_string(kQueued + 10) + ")");
    CHECK(got_a.inOrder(kQueued + 10), "'a' in order");
    CHECK(a_on_first.load() == 0, "none of it on the first executor's thread (" +
                                  std::to_string(a_on_first.load()) + ")");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 7 ───────────────────────────────────────────────────────────────

template <typename Exec>
static void destroyNodeWhileSpinning(const char* label, int domain_id)
{
    comm::Domain domain(domain_id);
    comm::Node node_a("life_keep", domain, processOnly());
    comm::Node node_p("life_feed", domain, processOnly());

    Received got_a;
    auto sub_a = node_a.createSubscriber<int>("life/destroy/a", std::ref(got_a));
    auto pub_a = node_p.createPublisher<int>("life/destroy/a");
    auto pub_x = node_p.createPublisher<int>("life/destroy/x");

    Exec exec;
    exec.addNode(node_a);
    Spinning spin(exec);
    Feeder feeder({pub_x, pub_a});

    // Nodes come and go on the same executor while 'a' keeps receiving.
    constexpr int kRounds = 40;
    int served = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        std::atomic<int> got_x{0};
        auto node_x = std::make_unique<comm::Node>("life_guest", domain, processOnly());
        auto sub_x  = node_x->createSubscriber<int>("life/destroy/x", [&got_x](const int&) { got_x.fetch_add(1); });
        exec.addNode(*node_x);
        if (waitFor([&] { return got_x.load() >= 20; }, 1000ms))
            ++served;
        sub_x.reset();
        node_x.reset(); // gone, with messages on their way to it
    }

    const int sent = feeder.finish();
    const bool a_done = waitFor([&] { return got_a.count.load() == sent; });
    spin.finish();

    CHECK(served == kRounds, std::string(label) + ": every short-lived node was served (" +
                             std::to_string(served) + " of " + std::to_string(kRounds) + ")");
    CHECK(a_done, std::string(label) + ": the node that stayed got everything (" +
                  std::to_string(got_a.count.load()) + " of " + std::to_string(sent) + ")");
    CHECK(got_a.inOrder(sent), std::string(label) + ": in order");
}

static void testDestroyNodeWhileSpinning()
{
    std::cout << "[7] a node destroyed while its executor spins ... " << std::flush;
    const int failed_before = tests_failed;
    destroyNodeWhileSpinning<comm::SingleThreadedExecutor>("single", 750);
    destroyNodeWhileSpinning<comm::SeqOrderedExecutor>("seq", 751);
    destroyNodeWhileSpinning<comm::MultiThreadedExecutor>("multi", 752);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 8 ───────────────────────────────────────────────────────────────

template <typename Exec>
static void executorDestroyedFirst(const char* label, int domain_id, bool holds_back)
{
    comm::Domain domain(domain_id);
    comm::Node node("life_orphan", domain, processOnly());

    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/orphan", [&](const int&) { got.fetch_add(1); });
    auto pub = node.createPublisher<int>("life/orphan");
    Feeder feeder({pub}); // keeps publishing through all of it

    int served = 0;
    constexpr int kRounds = 30;
    for (int round = 0; round < kRounds; ++round)
    {
        auto exec = std::make_unique<Exec>();
        exec->addNode(node);
        const int before = got.load();
        {
            Spinning spin(*exec);
            if (waitFor([&] { return got.load() >= before + 50; }, 1000ms))
                ++served;
        }
        exec.reset(); // the node still thinks it has an executor, unless told
        std::this_thread::sleep_for(1ms);
    }

    const int sent = feeder.finish();

    // Whatever was published in between is still there for the next executor.
    comm::SingleThreadedExecutor last;
    last.addNode(node);
    Spinning spin(last);
    // Everything, or — when executors held some back — until nothing more
    // comes for a while (slow builds, sanitizers: not a fixed time).
    bool all = false;
    if (holds_back)
    {
        int seen = -1;
        for (int i = 0; i < 100 && got.load() != sent && got.load() != seen; ++i)
        {
            seen = got.load();
            std::this_thread::sleep_for(200ms);
        }
        all = got.load() == sent;
    }
    else
    {
        all = waitFor([&] { return got.load() == sent; }, 3000ms);
    }
    spin.finish();

    CHECK(served == kRounds, std::string(label) + ": every executor delivered (" +
                             std::to_string(served) + " of " + std::to_string(kRounds) + ")");
    // An ordering executor drops what it had taken from the subscriber and
    // was still holding back when it went.
    if (holds_back)
        CHECK(got.load() > sent * 3 / 4, std::string(label) + ": only what an executor was holding is lost (" +
                                         std::to_string(got.load()) + " of " + std::to_string(sent) + ")");
    else
        CHECK(all, std::string(label) + ": nothing was lost between executors (" +
                   std::to_string(got.load()) + " of " + std::to_string(sent) + ")");
}

static void testExecutorDestroyedFirst()
{
    std::cout << "[8] an executor destroyed before its node ... " << std::flush;
    const int failed_before = tests_failed;
    executorDestroyedFirst<comm::SingleThreadedExecutor>("single", 760, false);
    executorDestroyedFirst<comm::SeqOrderedExecutor>("seq", 761, true);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 9 ───────────────────────────────────────────────────────────────

static void testHandleOutlivesNode()
{
    std::cout << "[9] a subscriber handle that outlives its node ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(770);
    std::atomic<int> got{0};
    std::shared_ptr<comm::Subscriber<int>> kept;
    {
        comm::Node node("life_short", domain, processOnly());
        comm::SingleThreadedExecutor exec;
        exec.addNode(node);
        kept = node.createSubscriber<int>("life/short", [&](const int&) { got.fetch_add(1); });
        auto pub = node.createPublisher<int>("life/short");
        Spinning spin(exec);
        pub->publish(1);
        waitFor([&] { return got.load() == 1; });
    }
    kept->stop();  // a no-op by now
    kept.reset();  // must not reach for the node

    CHECK(got.load() == 1, "delivered while the node lived");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 10 ──────────────────────────────────────────────────────────────

static void publisherOutlivesNode(const char* label, int domain_id, comm::Reach reach)
{
    comm::Domain domain(static_cast<size_t>(domain_id));

    comm::Node listener("life_pub_listener", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(listener);
    std::atomic<int> got{0};
    auto sub = listener.createSubscriber<int>("life/pub_kept", [&](const int&) { got.fetch_add(1); });
    Spinning spin(exec);

    std::shared_ptr<comm::Publisher<int>> kept;
    {
        comm::NodeOptions opts;
        opts.reach = reach;
        DoomedNode node("life_pub_short", domain, opts);
        kept = node->createPublisher<int>("life/pub_kept");
        kept->publish(1);
        waitFor([&] { return got.load() == 1; });
    }

    // The node is gone.  Its publisher is out of service, and harmless.
    for (int i = 0; i < 10; ++i)
        kept->publish(i);
    kept->emplace(5);
    auto loan = kept->loan();
    const bool loaned = static_cast<bool>(loan);
    if (loaned)
    {
        *loan = 7;
        kept->publish(std::move(loan));
    }
    std::this_thread::sleep_for(50ms);
    kept.reset(); // must not reach for the node

    CHECK(loaned, std::string(label) + ": loan() still hands out a message");
    CHECK(got.load() == 1, std::string(label) + ": delivered while the node lived, nothing after (" +
                               std::to_string(got.load()) + ")");
}

static void testPublisherOutlivesNode()
{
    std::cout << "[10] a publisher handle that outlives its node ... " << std::flush;
    const int failed_before = tests_failed;
    publisherOutlivesNode("process", 780, comm::Reach::Process);
    publisherOutlivesNode("machine", 781, comm::Reach::Machine);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 11 ──────────────────────────────────────────────────────────────

static void testNodeStopStopsPublishers()
{
    std::cout << "[11] Node::stop() takes the node's publishers out of service ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(790);
    comm::Node talker("life_stop_talker", domain, processOnly());
    comm::Node listener("life_stop_listener", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(listener);
    std::atomic<int> got{0};
    auto sub = listener.createSubscriber<int>("life/node_stop", [&](const int&) { got.fetch_add(1); });
    auto pub = talker.createPublisher<int>("life/node_stop");
    Spinning spin(exec);

    for (int i = 0; i < 10; ++i)
        pub->publish(i);
    CHECK(waitFor([&] { return got.load() == 10; }), "delivered before Node::stop()");

    talker.stop();
    for (int i = 0; i < 10; ++i)
        pub->publish(i);
    std::this_thread::sleep_for(50ms);
    CHECK(got.load() == 10, "nothing leaves a stopped node (" + std::to_string(got.load() - 10) +
                                " of 10 did)");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 12 ──────────────────────────────────────────────────────────────

static void testDestroyNodeWhilePublishing()
{
    std::cout << "[12] a node destroyed while its publishers are in use ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(800);
    comm::Node listener("life_race_listener", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(listener);
    std::atomic<int> got{0};
    auto sub = listener.createSubscriber<int>("life/pub_race", [&](const int&) { got.fetch_add(1); });
    Spinning spin(exec);

    constexpr int kRounds = 20;
    int fed = 0, leaked = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        DoomedNode node("life_race_talker", domain, processOnly());
        std::vector<std::shared_ptr<comm::Publisher<int>>> pubs;
        for (int i = 0; i < 3; ++i)
            pubs.push_back(node->createPublisher<int>("life/pub_race"));

        const int before = got.load();
        Feeder feeder(std::move(pubs)); // keeps the handles, and keeps publishing
        if (waitFor([&] { return got.load() > before + 50; }))
            ++fed;

        node.destroy();

        // What was on its way arrives; what is published from now on does not.
        std::this_thread::sleep_for(30ms);
        const int settled = got.load();
        const int sent = feeder.sent();
        waitFor([&] { return feeder.sent() > sent + 200; });
        feeder.finish();
        std::this_thread::sleep_for(10ms);
        if (got.load() != settled)
            ++leaked;
    } // the handles go last, after their node

    CHECK(fed == kRounds, "every node's publishers delivered while it lived (" + std::to_string(fed) +
                              " of " + std::to_string(kRounds) + ")");
    CHECK(leaked == 0, "nothing was delivered for a node that is gone (in " + std::to_string(leaked) +
                           " of " + std::to_string(kRounds) + " rounds)");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 13 ──────────────────────────────────────────────────────────────

static void testTopicUsedAgain()
{
    std::cout << "[13] a topic used again after every endpoint of it is gone ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(810);
    constexpr int kRounds = 3;
    int delivered = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        comm::Node node("life_again", domain, processOnly());
        comm::SingleThreadedExecutor exec;
        exec.addNode(node);
        std::atomic<int> got{0};
        auto sub = node.createSubscriber<int>("life/again", [&](const int&) { got.fetch_add(1); });
        auto pub = node.createPublisher<int>("life/again");
        pub->publish(round);
        exec.spinSome();
        if (got.load() == 1)
            ++delivered;
    } // the node and both endpoints go, and the topic with them

    CHECK(delivered == kRounds, "the topic works every time it is set up (" + std::to_string(delivered) +
                                    " of " + std::to_string(kRounds) + ")");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 14 ──────────────────────────────────────────────────────────────

static void testPublisherStop()
{
    std::cout << "[14] Publisher::stop() ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(820);
    comm::Node talker("life_pubstop_talker", domain, processOnly());
    comm::Node listener("life_pubstop_listener", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(listener);
    std::atomic<int> got{0};
    auto sub = listener.createSubscriber<int>("life/pub_stop", [&](const int&) { got.fetch_add(1); });
    auto a = talker.createPublisher<int>("life/pub_stop");
    auto b = talker.createPublisher<int>("life/pub_stop");
    Spinning spin(exec);

    a->publish(1);
    b->publish(1);
    CHECK(waitFor([&] { return got.load() == 2; }), "both publishers deliver");

    a->stop();
    a->stop(); // again: nothing happens
    a->publish(2);
    a->publish(std::make_shared<int>(2));
    a->emplace(2);
    auto loan = a->loan();
    const bool loaned = static_cast<bool>(loan);
    if (loaned)
        a->publish(std::move(loan));
    std::this_thread::sleep_for(30ms);
    CHECK(loaned, "a stopped publisher still hands out a loan");
    CHECK(!loan, "and takes it, like any publish()");
    CHECK(got.load() == 2, "nothing is delivered for a stopped publisher (" +
                               std::to_string(got.load() - 2) + ")");

    b->publish(3);
    CHECK(waitFor([&] { return got.load() == 3; }), "the node's other publisher is unaffected");

    // Stopped under the feet of a thread that keeps publishing through it.
    const int before = got.load();
    Feeder feeder({b});
    const bool fed = waitFor([&] { return got.load() > before + 50; });
    b->stop();
    std::this_thread::sleep_for(30ms);
    const int settled = got.load();
    const int sent = feeder.sent();
    waitFor([&] { return feeder.sent() > sent + 200; });
    feeder.finish();
    std::this_thread::sleep_for(10ms);
    CHECK(fed, "delivering while another thread publishes");
    CHECK(got.load() == settled, "stopped while another thread publishes: nothing more arrives (" +
                                     std::to_string(got.load() - settled) + ")");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 15 ──────────────────────────────────────────────────────────────

static void testStopFromTwoThreads()
{
    std::cout << "[15] stop() from two threads at once ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(830);
    comm::Node node("life_twostop", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    Spinning spin(exec);

    // The first stop() has to wait for a slow callback; the second comes
    // while it does, and must not return before the subscriber is stopped.
    constexpr int kRounds = 10;
    int started = 0, early = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        const std::string topic = "life/twostop/" + std::to_string(round);
        std::atomic<bool> in_callback{false};
        std::atomic<int>  calls{0};
        auto sub = node.createSubscriber<int>(topic, [&](const int&) {
            in_callback.store(true);
            calls.fetch_add(1);
            std::this_thread::sleep_for(3ms);
            in_callback.store(false);
        });
        auto pub = node.createPublisher<int>(topic);
        for (int i = 0; i < 100; ++i)
            pub->publish(i);
        if (waitFor([&] { return in_callback.load(); }))
            ++started;

        std::thread first([&] { sub->stop(); });
        std::this_thread::sleep_for(500us); // the first is waiting for the callback by now
        sub->stop();
        if (in_callback.load())
            ++early;
        first.join();
    }

    CHECK(started == kRounds, "every round had a callback running");
    CHECK(early == 0, "the second stop() returned while the callback was still running (in " +
                          std::to_string(early) + " of " + std::to_string(kRounds) + " rounds)");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 16 ──────────────────────────────────────────────────────────────

static void testHandlesDroppedDuringNodeDestruction()
{
    std::cout << "[16] handles dropped while their node is destroyed elsewhere ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(840);
    constexpr int kRounds = 300;
    int done = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        DoomedNode node("life_drop", domain, processOnly());
        comm::SingleThreadedExecutor exec;
        exec.addNode(*node.get());
        auto group = std::make_unique<comm::CallbackGroup>(*node.get());
        auto sub_a = node->createSubscriber<int>("life/drop", [](const int&) {});
        auto sub_b = node->createSubscriber<int>("life/drop", [](const int&) {}, *group);
        auto pub = node->createPublisher<int>("life/drop");
        pub->publish(round);

        std::atomic<bool> go{false};
        std::thread dropper([&] {
            while (!go.load())
                std::this_thread::yield();
            pub.reset();
            sub_a.reset();
            sub_b.reset();
        });
        if (round & 1)
            std::this_thread::yield();
        go.store(true);
        node.destroy();
        dropper.join();
        group.reset(); // a callback group of the caller's may go after its node as well
        ++done;
    }

    CHECK(done == kRounds, "survived");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 17 ──────────────────────────────────────────────────────────────

static void testDroppedHandleUnsubscribes()
{
    std::cout << "[17] dropping the handle unsubscribes ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(850);
    comm::Node node("life_handle", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    Spinning spin(exec);

    std::atomic<int> got_a{0}, got_b{0};
    auto sub_a = node.createSubscriber<int>("life/handle", [&](const int&) { got_a.fetch_add(1); });
    auto sub_b = node.createSubscriber<int>("life/handle", [&](const int&) { got_b.fetch_add(1); });
    auto pub = node.createPublisher<int>("life/handle");
    std::weak_ptr<comm::Subscriber<int>> watch_a = sub_a;
    std::weak_ptr<comm::Publisher<int>> watch_pub = pub;

    pub->publish(1);
    CHECK(waitFor([&] { return got_a.load() == 1 && got_b.load() == 1; }), "both subscribers receive");

    sub_a.reset();
    CHECK(watch_a.expired(), "the subscriber is destroyed with its last handle");
    for (int i = 0; i < 10; ++i)
        pub->publish(i);
    CHECK(waitFor([&] { return got_b.load() == 11; }), "the other subscriber of the topic carries on");
    CHECK(got_a.load() == 1, "nothing is delivered to the one that was dropped (" +
                                 std::to_string(got_a.load() - 1) + ")");

    pub.reset();
    CHECK(watch_pub.expired(), "the publisher is destroyed with its last handle");

    // The node is none the worse for it.
    auto pub2 = node.createPublisher<int>("life/handle");
    pub2->publish(1);
    CHECK(waitFor([&] { return got_b.load() == 12; }), "the node goes on working");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 18 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void dropWhileSpinning(const char* label, int domain_id)
{
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_dropspin", domain, processOnly());
    Exec exec;
    exec.addNode(node);
    Spinning spin(exec);
    Feeder feeder({node.createPublisher<int>("life/dropspin")});

    constexpr int kRounds = 60;
    int served = 0, late = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        auto calls = std::make_shared<std::atomic<int>>(0);
        auto sub = node.createSubscriber<int>("life/dropspin", [calls](const int&) { calls->fetch_add(1); });
        if (waitFor([&] { return calls->load() > 20; }))
            ++served;
        sub.reset(); // callbacks are over when this returns
        const int then = calls->load();
        std::this_thread::sleep_for(1ms);
        if (calls->load() != then)
            ++late;
    }
    feeder.finish();

    CHECK(served == kRounds, std::string(label) + ": every subscriber received before it was dropped (" +
                                 std::to_string(served) + " of " + std::to_string(kRounds) + ")");
    CHECK(late == 0, std::string(label) + ": a callback ran after the handle was dropped (in " +
                         std::to_string(late) + " rounds)");
}

static void testDropWhileSpinning()
{
    std::cout << "[18] handles dropped while the executor spins ... " << std::flush;
    const int failed_before = tests_failed;
    dropWhileSpinning<comm::SingleThreadedExecutor>("single", 860);
    dropWhileSpinning<comm::MultiThreadedExecutor>("multi", 861);
    dropWhileSpinning<comm::SeqOrderedExecutor>("seq", 862);
    dropWhileSpinning<comm::TimeOrderedExecutor>("time", 863);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 19 ──────────────────────────────────────────────────────────────

static void testDropInCallbackWhileNodeMoves()
{
    std::cout << "[19] a handle dropped in a callback while the node changes executor ... " << std::flush;
    const int failed_before = tests_failed;

    // The callback of one subscriber drops another, which has to wait for
    // whoever is visiting it — and that may be removeNode(), waiting in turn
    // for the executor this callback runs on.
    comm::Domain domain(870);
    comm::Node node("life_dropcb", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);

    std::mutex victim_mutex;
    std::shared_ptr<comm::Subscriber<int>> victim;
    std::atomic<int> dropped{0};
    auto trigger = node.createSubscriber<int>("life/dropcb/trigger", [&](const int&) {
        std::shared_ptr<comm::Subscriber<int>> mine;
        {
            std::lock_guard lock(victim_mutex);
            mine = std::move(victim);
        }
        if (mine)
        {
            mine.reset();
            dropped.fetch_add(1);
        }
    });
    auto pub = node.createPublisher<int>("life/dropcb/trigger");
    Spinning spin(exec);

    constexpr int kRounds = 200;
    for (int round = 0; round < kRounds; ++round)
    {
        {
            std::lock_guard lock(victim_mutex);
            victim = node.createSubscriber<int>("life/dropcb/victim", [](const int&) {});
        }
        pub->publish(round);
        if (round & 1)
            std::this_thread::yield();
        exec.removeNode(node);
        exec.addNode(node);
        waitFor([&] { return dropped.load() == round + 1; });
    }

    CHECK(dropped.load() == kRounds, "every victim was dropped by the callback (" +
                                         std::to_string(dropped.load()) + " of " + std::to_string(kRounds) + ")");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 20 ──────────────────────────────────────────────────────────────

static void testGroupCreatedAfterAddNode()
{
    std::cout << "[20] a callback group created after addNode() ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(880);
    comm::Node node("life_lategroup", domain, processOnly());
    comm::MultiThreadedExecutor exec(2);
    exec.addNode(node);
    Spinning spin(exec);

    // The group did not exist when the executor took the node over.
    comm::CallbackGroup group(node, comm::CallbackGroupType::Reentrant);
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/lategroup", [&](const int&) { got.fetch_add(1); }, group);
    auto pub = node.createPublisher<int>("life/lategroup");
    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    CHECK(waitFor([&] { return got.load() == 10; }),
          "its subscribers are served (" + std::to_string(got.load()) + " of 10)");
    sub.reset(); // before the group it is in
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 21 ──────────────────────────────────────────────────────────────

static void testSubscribersComeAndGoUnderLoad()
{
    std::cout << "[21] subscribers come and go while several threads publish ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(890);
    comm::Node node("life_churn", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(node);
    Spinning spin(exec);

    // One publisher shared by three threads, and a second one beside it:
    // a subscriber that leaves has to wait for all of them.
    std::atomic<int> steady{0};
    auto keeper = node.createSubscriber<int>("life/churn", [&](const int&) { steady.fetch_add(1); });

    auto shared = node.createPublisher<int>("life/churn");
    auto other = node.createPublisher<int>("life/churn");
    std::atomic<bool> publishing{true};
    std::atomic<long long> published{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
    {
        threads.emplace_back([&, t] {
            auto& pub = t < 3 ? shared : other;
            int i = 0;
            while (publishing.load())
            {
                pub->publish(i++);
                published.fetch_add(1, std::memory_order_relaxed);
                if ((i & 31) == 0)
                    std::this_thread::sleep_for(100us); // a pace the executor keeps up with
            }
        });
    }

    constexpr int kRounds = 150;
    int served = 0, late = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        auto calls = std::make_shared<std::atomic<int>>(0);
        auto sub = node.createSubscriber<int>("life/churn", [calls](const int&) { calls->fetch_add(1); });
        if (waitFor([&] { return calls->load() > 5; }))
            ++served;
        sub.reset();
        const int then = calls->load();
        std::this_thread::sleep_for(200us);
        if (calls->load() != then)
            ++late;
    }

    publishing.store(false);
    for (auto& thread : threads)
        thread.join();
    const long long sent = published.load();
    const bool all = waitFor([&] { return steady.load() == sent; }, 10000ms);

    CHECK(served == kRounds, "every subscriber that came was served (" + std::to_string(served) + " of " +
                                 std::to_string(kRounds) + ")");
    CHECK(late == 0, "none was called after it had gone (" + std::to_string(late) + " rounds)");
    CHECK(all, "the one that stayed missed nothing (" + std::to_string(steady.load()) + " of " +
                   std::to_string(sent) + ")");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 22 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void stopUnderOverload(const char* label, int domain_id)
{
    // Publishers that do not let up: the subscriber's queue never runs
    // empty.  The executor must still come round to the one who wants the
    // subscriber stopped, and to its other subscribers.
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_overload", domain, processOnly());
    Exec exec;
    exec.addNode(node);
    Spinning spin(exec);

    std::atomic<int> flooded{0}, quiet{0};
    auto busy = node.createSubscriber<int>("life/overload/busy", [&](const int&) { flooded.fetch_add(1); });
    auto calm = node.createSubscriber<int>("life/overload/calm", [&](const int&) { quiet.fetch_add(1); });
    auto calm_pub = node.createPublisher<int>("life/overload/calm");

    std::atomic<bool> publishing{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; ++t)
    {
        threads.emplace_back([&] {
            auto pub = node.createPublisher<int>("life/overload/busy");
            for (int i = 0; publishing.load(); ++i)
                pub->publish(i);
        });
    }

    std::this_thread::sleep_for(150ms); // the queue is long by now, and growing
    calm_pub->publish(1);
    const bool calm_served = waitFor([&] { return quiet.load() == 1; }, 5000ms);

    std::atomic<bool> stopped{false};
    std::thread stopper([&] {
        busy->stop();
        stopped.store(true);
    });
    const bool returned = waitFor([&] { return stopped.load(); }, 10000ms);

    publishing.store(false);
    for (auto& thread : threads)
        thread.join();
    stopper.join(); // returns now at the latest: nobody publishes any more

    CHECK(calm_served, std::string(label) + ": another subscriber of the executor is served meanwhile");
    CHECK(returned, std::string(label) + ": stop() returns while the publishers keep going");
    CHECK(flooded.load() > 0, std::string(label) + ": the flooded subscriber was being served (" +
                                  std::to_string(flooded.load()) + " callbacks; the other " +
                                  std::to_string(quiet.load()) + ")");
}

static void testStopUnderOverload()
{
    std::cout << "[22] stop() while publishers outpace the executor ... " << std::flush;
    const int failed_before = tests_failed;
    stopUnderOverload<comm::SingleThreadedExecutor>("single", 900);
    stopUnderOverload<comm::MultiThreadedExecutor>("multi", 901);
    stopUnderOverload<comm::SeqOrderedExecutor>("seq", 902);
    stopUnderOverload<comm::TimeOrderedExecutor>("time", 903);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 23 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void destroyExecutorWhileSpinning(const char* label, int domain_id)
{
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_execgone", domain, processOnly());

    std::atomic<int> got{0};
    std::atomic<bool> in_callback{false};
    auto sub = node.createSubscriber<int>("life/execgone", [&](const int&) {
        in_callback.store(true);
        std::this_thread::sleep_for(1ms);
        got.fetch_add(1);
        in_callback.store(false);
    });
    auto pub = node.createPublisher<int>("life/execgone");

    auto exec = std::make_unique<Exec>();
    exec->addNode(node);
    std::thread spinner([raw = exec.get()] { raw->spin(); });
    for (int i = 0; i < 200; ++i)
        pub->publish(i);
    const bool served = waitFor([&] { return got.load() >= 3; });

    // The thread is in spin(), most likely in a callback.  The destructor
    // has to see it out before the executor's memory goes.
    exec.reset();
    const bool callback_at_return = in_callback.load();
    const int then = got.load();
    std::this_thread::sleep_for(20ms);
    const int later = got.load();
    spinner.join();

    CHECK(served, std::string(label) + ": the executor was delivering");
    CHECK(!callback_at_return, std::string(label) + ": no callback was running when the destructor returned");
    CHECK(later == then, std::string(label) + ": none ran afterwards (" + std::to_string(later - then) + ")");
}

static void testDestroyExecutorWhileSpinning()
{
    std::cout << "[23] an executor destroyed while a thread is in spin() ... " << std::flush;
    const int failed_before = tests_failed;
    destroyExecutorWhileSpinning<comm::SingleThreadedExecutor>("single", 910);
    destroyExecutorWhileSpinning<comm::MultiThreadedExecutor>("multi", 911);
    destroyExecutorWhileSpinning<comm::SeqOrderedExecutor>("seq", 912);
    destroyExecutorWhileSpinning<comm::TimeOrderedExecutor>("time", 913);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 24 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void executorOwnThread(const char* label, int domain_id)
{
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_start", domain, processOnly());

    std::atomic<int> got{0};
    std::atomic<int> on_caller{0};
    const auto caller = std::this_thread::get_id();
    auto sub = node.createSubscriber<int>("life/start", [&](const int&) {
        if (std::this_thread::get_id() == caller)
            on_caller.fetch_add(1);
        got.fetch_add(1);
    });
    auto pub = node.createPublisher<int>("life/start");

    {
        Exec exec;
        exec.addNode(node);
        exec.start();
        exec.start(); // already running: nothing happens

        for (int i = 0; i < 10; ++i)
            pub->publish(i);
        CHECK(waitFor([&] { return got.load() == 10; }),
              std::string(label) + ": callbacks run without anybody calling spin()");
        CHECK(on_caller.load() == 0, std::string(label) + ": on the executor's thread, not ours");

        exec.stop();
        exec.join();
        for (int i = 0; i < 5; ++i)
            pub->publish(i);
        std::this_thread::sleep_for(20ms);
        CHECK(got.load() == 10, std::string(label) + ": nothing runs after stop() and join() (" +
                                    std::to_string(got.load() - 10) + ")");

        exec.start();
        CHECK(waitFor([&] { return got.load() == 15; }),
              std::string(label) + ": started again, it takes up what was queued meanwhile");
        // Leaves the scope spinning: the destructor stops and collects the thread.
    }

    pub->publish(0);
    std::this_thread::sleep_for(20ms);
    CHECK(got.load() == 15, std::string(label) + ": and nothing after the executor is gone");
}

static void testExecutorOwnThread()
{
    std::cout << "[24] start(): the executor runs on a thread of its own ... " << std::flush;
    const int failed_before = tests_failed;
    executorOwnThread<comm::SingleThreadedExecutor>("single", 920);
    executorOwnThread<comm::MultiThreadedExecutor>("multi", 921);
    executorOwnThread<comm::SeqOrderedExecutor>("seq", 922);
    executorOwnThread<comm::TimeOrderedExecutor>("time", 923);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 25 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void stopExecutorFromCallback(const char* label, int domain_id, comm::CallbackGroupType group_type)
{
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_execstop", domain, processOnly());
    comm::CallbackGroup group(node, group_type);

    Exec exec;
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/execstop", [&](const int&) {
        if (got.fetch_add(1) == 4)
            exec.stop(); // on the executor's own thread, or one of its pool
    }, group);
    auto pub = node.createPublisher<int>("life/execstop");

    exec.addNode(node);
    exec.start();
    for (int i = 0; i < 5; ++i)
        pub->publish(i);

    std::atomic<bool> joined{false};
    std::thread joiner([&] {
        waitFor([&] { return got.load() >= 5; });
        exec.join();
        joined.store(true);
    });
    const bool ended = waitFor([&] { return joined.load(); }, 5000ms);
    CHECK(ended, std::string(label) + ": spin() ended after stop() from a callback");
    if (!ended)
        std::_Exit(4); // the joiner is stuck; nothing sensible can follow
    joiner.join();
    sub.reset(); // before the group it is in
}

static void testStopExecutorFromCallback()
{
    std::cout << "[25] Executor::stop() from a callback ... " << std::flush;
    const int failed_before = tests_failed;
    using Type = comm::CallbackGroupType;
    stopExecutorFromCallback<comm::SingleThreadedExecutor>("single", 930, Type::MutuallyExclusive);
    stopExecutorFromCallback<comm::MultiThreadedExecutor>("multi", 931, Type::MutuallyExclusive);
    stopExecutorFromCallback<comm::MultiThreadedExecutor>("multi, pool thread", 932, Type::Reentrant);
    stopExecutorFromCallback<comm::SeqOrderedExecutor>("seq", 933, Type::MutuallyExclusive);
    stopExecutorFromCallback<comm::TimeOrderedExecutor>("time", 934, Type::MutuallyExclusive);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 26 ──────────────────────────────────────────────────────────────

static void testScopedNode()
{
    std::cout << "[26] ScopedNode ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(940);
    comm::Node node("life_scoped", domain, processOnly());
    comm::SingleThreadedExecutor exec;
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/scoped", [&](const int&) { got.fetch_add(1); });
    auto pub = node.createPublisher<int>("life/scoped");

    {
        comm::ScopedNode lent(exec, node);
        pub->publish(1);
        exec.spinSome();
        CHECK(got.load() == 1, "inside the scope the executor serves the node");
    }

    pub->publish(2);
    exec.spinSome();
    CHECK(got.load() == 1, "outside it does not");

    exec.addNode(node);
    exec.spinSome();
    CHECK(got.load() == 2, "and what arrived meanwhile was kept for the next executor");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 27 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void startStoppedAtOnce(const char* label, int domain_id)
{
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_startstop", domain, processOnly());

    Exec exec;
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/startstop", [&](const int&) {
        got.fetch_add(1);
        exec.stop(); // before start() may have had a look at the executor
    });
    auto pub = node.createPublisher<int>("life/startstop");
    exec.addNode(node);

    // start() returns once the executor is spinning.  Here it has stopped
    // again by then, or nearly: start() must not wait for a state that has
    // already passed.  (If it does, this hangs, and the watchdog ends the run.)
    constexpr int kRounds = 200;
    int returned = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        pub->publish(round); // waiting in the queue when the executor starts
        exec.start();
        exec.join();
        ++returned;
    }

    CHECK(returned == kRounds, std::string(label) + ": start() returned every time");
    CHECK(got.load() == kRounds, std::string(label) + ": each round delivered its message (" +
                                     std::to_string(got.load()) + ")");
}

static void testStartStoppedAtOnce()
{
    std::cout << "[27] start() when the first callback stops the executor ... " << std::flush;
    const int failed_before = tests_failed;
    startStoppedAtOnce<comm::SingleThreadedExecutor>("single", 950);
    startStoppedAtOnce<comm::MultiThreadedExecutor>("multi", 951);
    startStoppedAtOnce<comm::SeqOrderedExecutor>("seq", 952);
    startStoppedAtOnce<comm::TimeOrderedExecutor>("time", 953);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 28 ──────────────────────────────────────────────────────────────

static void testSubscriberCount()
{
    std::cout << "[28] subscriberCount(), in this process and in others ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(960);
    comm::Node node("life_count", domain, processOnly());
    auto pub = node.createPublisher<int>("life/count");
    auto elsewhere = node.createPublisher<int>("life/count/other");

    CHECK(pub->subscriberCount() == 0, "none to begin with");

    auto first = node.createSubscriber<int>("life/count", [](const int&) {});
    CHECK(pub->subscriberCount() == 1, "one subscriber, counted as soon as it exists");
    CHECK(elsewhere->subscriberCount() == 0, "a publisher of another topic does not count it");

    auto second = node.createSubscriber<int>("life/count", [](const int&) {});
    CHECK(pub->subscriberCount() == 2, "two");
    CHECK(pub->intraProcessSubscriberCount() == 2 && pub->interProcessSubscriberCount() == 0,
          "both of them in this process, none in another");

    first->stop();
    CHECK(pub->subscriberCount() == 1, "a stopped subscriber is not counted");
    second.reset();
    CHECK(pub->subscriberCount() == 0, "nor one whose handle was dropped");

    pub->stop();
    auto third = node.createSubscriber<int>("life/count", [](const int&) {});
    CHECK(pub->subscriberCount() == 0, "a stopped publisher reaches nobody");
    std::cout << verdict(failed_before) << "\n";
}

// ─── Test 29 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void callbackForms(const char* label, int domain_id)
{
    // How a message is kept until its callback runs depends on its type: an
    // int by value, a string behind a shared_ptr.  What the callback takes
    // does not: either form, for either kind.
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_forms", domain, processOnly());

    std::atomic<int> small_ref{0}, small_ptr{0}, small_const_ptr{0}, small_generic{0};
    std::atomic<int> large_ref{0}, large_ptr{0}, large_generic{0};
    std::atomic<bool> values_ok{true};
    auto expect = [&](bool ok) { if (!ok) values_ok.store(false); };

    auto s1 = node.createSubscriber<int>("life/forms/small", [&](const int& v) { expect(v == 7); small_ref.fetch_add(1); });
    auto s2 = node.createSubscriber<int>("life/forms/small", [&](std::shared_ptr<int> v) { expect(*v == 7); small_ptr.fetch_add(1); });
    auto s3 = node.createSubscriber<int>("life/forms/small",
                                         [&](std::shared_ptr<const int> v) { expect(*v == 7); small_const_ptr.fetch_add(1); });
    // One that could take either gets the reference: `v + 0` would not compile for a pointer.
    auto s4 = node.createSubscriber<int>("life/forms/small", [&](const auto& v) { expect(v + 0 == 7); small_generic.fetch_add(1); });

    auto l1 = node.createSubscriber<std::string>("life/forms/large",
                                                 [&](const std::string& v) { expect(v == "seven"); large_ref.fetch_add(1); });
    auto l2 = node.createSubscriber<std::string>("life/forms/large",
                                                 [&](std::shared_ptr<std::string> v) { expect(*v == "seven"); large_ptr.fetch_add(1); });
    auto l3 = node.createSubscriber<std::string>("life/forms/large",
                                                 [&](const auto& v) { expect(v.size() == 5); large_generic.fetch_add(1); });

    auto small = node.createPublisher<int>("life/forms/small");
    auto large = node.createPublisher<std::string>("life/forms/large");

    Exec exec;
    exec.addNode(node);
    exec.start();
    small->publish(7);
    large->publish(std::string("seven"));

    const bool all = waitFor([&] {
        return small_ref.load() == 1 && small_ptr.load() == 1 && small_const_ptr.load() == 1 && small_generic.load() == 1 &&
               large_ref.load() == 1 && large_ptr.load() == 1 && large_generic.load() == 1;
    });
    CHECK(all, std::string(label) + ": every form of callback got the message");
    CHECK(values_ok.load(), std::string(label) + ": and the right one");
}

static void testCallbackForms()
{
    std::cout << "[29] a callback takes the message by reference or by pointer ... " << std::flush;
    const int failed_before = tests_failed;
    callbackForms<comm::SingleThreadedExecutor>("single", 970);
    callbackForms<comm::SeqOrderedExecutor>("seq", 971);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Main ─────────────────────────────────────────────────────────────────

// ─── Test 30 ──────────────────────────────────────────────────────────────

template <typename Exec>
static void destroyExecutorWhileDropping(const char* label, int domain_id)
{
    // A subscriber that keeps one message: every other one is dropped as it
    // is published, and its number given back to the executor (skipSeq()).
    // The executor is destroyed without its node being taken away first,
    // while that goes on: until the node is let go of, the publishers still
    // call into the executor — which must still be whole then.
    comm::Domain domain(static_cast<size_t>(domain_id));
    comm::Node node("life_dropping", domain, processOnly());
    comm::SubscriberOptions latest;
    latest.qos.keep_last = 1;
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/dropping", [&](const int&) { got.fetch_add(1); }, latest);

    std::atomic<bool> publishing{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 2; ++t)
    {
        threads.emplace_back([&] {
            auto pub = node.createPublisher<int>("life/dropping");
            for (int i = 0; publishing.load(); ++i)
                pub->publish(i);
        });
    }

    int rounds = 0;
    for (; rounds < 20; ++rounds)
    {
        auto exec = std::make_unique<Exec>();
        exec->addNode(node);
        exec->start();
        std::this_thread::sleep_for(5ms);
        exec.reset(); // the node is still in it
    }
    publishing.store(false);
    for (auto& thread : threads)
        thread.join();

    // The last executor let go of the node: a new one takes it up.
    Exec exec;
    exec.addNode(node);
    const int before = got.load();
    auto pub = node.createPublisher<int>("life/dropping");
    pub->publish(1);
    exec.start();
    CHECK(waitFor([&] { return got.load() > before; }),
          std::string(label) + ": the node works on with the next executor");
    CHECK(rounds == 20, std::string(label) + ": every executor went");
}

static void testDestroyExecutorWhileDropping()
{
    std::cout << "[30] an executor destroyed while its node's publishers drop messages for it ... " << std::flush;
    const int failed_before = tests_failed;
    destroyExecutorWhileDropping<comm::SingleThreadedExecutor>("single", 960);
    destroyExecutorWhileDropping<comm::MultiThreadedExecutor>("multi", 961);
    destroyExecutorWhileDropping<comm::SeqOrderedExecutor>("seq", 962);
    destroyExecutorWhileDropping<comm::TimeOrderedExecutor>("time", 963);
    std::cout << verdict(failed_before) << "\n";
}

// ─── Tests 31–34: shutdown ────────────────────────────────────────────────

namespace
{
    /// Runs @p fn on a thread of its own; done() once it has returned.
    class Returns
    {
    public:
        template <typename Fn>
        explicit Returns(Fn fn) : thread_([this, fn = std::move(fn)]() mutable { fn(); done_.store(true); }) {}
        ~Returns()
        {
            if (thread_.joinable())
                thread_.join();
        }
        bool done() const { return done_.load(); }

    private:
        std::atomic<bool> done_{false};
        std::thread       thread_;
    };

    /// Collects the diagnostics with @p code reported while it lives.
    class Reports
    {
    public:
        explicit Reports(comm::DiagnosticCode code)
        {
            old_ = comm::setDiagnosticHandler([this, code](const comm::Diagnostic& d) {
                if (d.code == code)
                {
                    std::lock_guard lock(mutex_);
                    nodes_.emplace_back(d.node);
                }
            });
        }
        ~Reports() { comm::setDiagnosticHandler(std::move(old_)); }
        std::vector<std::string> nodes()
        {
            std::lock_guard lock(mutex_);
            return nodes_;
        }

    private:
        comm::DiagnosticHandler  old_;
        std::mutex               mutex_;
        std::vector<std::string> nodes_;
    };
}

static void testDomainShutdown()
{
    std::cout << "[31] Domain::shutdown() ends the spins of its nodes ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(980);
    comm::Domain other(981);
    comm::Node a("life_sd_a", domain, processOnly());
    comm::Node b("life_sd_b", domain, processOnly());
    comm::Node c("life_sd_c", domain, processOnly());
    comm::Node d("life_sd_d", other, processOnly());

    std::atomic<int> got_c{0};
    auto sub_c = c.createSubscriber<int>("life/sd", [&](const int&) { got_c.fetch_add(1); });
    auto pub_c = c.createPublisher<int>("life/sd");
    std::atomic<int> got_d{0};
    auto sub_d = d.createSubscriber<int>("life/sd", [&](const int&) { got_d.fetch_add(1); });
    auto pub_d = d.createPublisher<int>("life/sd");

    comm::SingleThreadedExecutor exec_c;
    exec_c.addNode(c);
    comm::SingleThreadedExecutor exec_d;
    exec_d.addNode(d);

    CHECK(domain.ok() && other.ok() && comm::ok(), "ok() before");
    {
        Returns spin_a([&] { comm::spin(a); });
        Returns spin_b([&] { comm::spin(b); });
        Returns spin_c([&] { exec_c.spin(); });
        Returns spin_d([&] { exec_d.spin(); });
        std::this_thread::sleep_for(30ms);
        pub_c->publish(1);
        CHECK(waitFor([&] { return got_c.load() == 1; }), "the executor delivers before");

        domain.shutdown();
        CHECK(!domain.ok(), "the domain is not ok() after");
        CHECK(other.ok() && comm::ok(), "nor is anything else affected");
        CHECK(waitFor([&] { return spin_a.done() && spin_b.done(); }), "both spin(node) returned");
        CHECK(waitFor([&] { return spin_c.done(); }), "the executor's spin() returned");

        pub_c->publish(2);
        pub_d->publish(1);
        CHECK(waitFor([&] { return got_d.load() == 1; }), "the other domain's executor still delivers");
        CHECK(got_c.load() == 1, "the stopped node's publisher publishes nothing");
        CHECK(!spin_d.done(), "and is still spinning");

        // Return at once: the executor holds a node of a domain that was shut
        // down, and the node is stopped.  (Each would hang otherwise.)
        if (spin_c.done())
            exec_c.spin();
        comm::spin(a);
        domain.shutdown(); // twice: nothing more happens
        exec_d.stop();
    }
    std::cout << verdict(failed_before) << "\n";
}

static void testCreatedAfterShutdown()
{
    std::cout << "[32] a node created after Domain::shutdown() is stopped ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(982);
    domain.shutdown();

    std::vector<std::string> said;
    {
        Reports reports(comm::DiagnosticCode::CreatedAfterShutdown);
        comm::Node probe("life_sd_late", domain, processOnly());
        said = reports.nodes();
    }
    CHECK(said.size() == 1 && said[0] == "life_sd_late", "CreatedAfterShutdown is reported for it (" +
                                                              std::to_string(said.size()) + ")");

    comm::Node late("life_sd_late2", domain, processOnly());
    std::atomic<int> got{0};
    auto sub = late.createSubscriber<int>("life/sd/late", [&](const int&) { got.fetch_add(1); });
    auto pub = late.createPublisher<int>("life/sd/late");
    pub->publish(1);
    CHECK(pub->subscriberCount() == 0, "its endpoints are stopped from the start");

    {
        Returns spin([&] { comm::spin(late); });
        CHECK(waitFor([&] { return spin.done(); }, 1000ms), "spin(node) returns at once");
        if (!spin.done())
            late.stop();
    }
    {
        comm::SingleThreadedExecutor exec;
        exec.addNode(late);
        Returns spin([&] { exec.spin(); });
        CHECK(waitFor([&] { return spin.done(); }, 1000ms), "an executor holding it does not spin");
        if (!spin.done())
            exec.stop();
    }
    CHECK(got.load() == 0, "nothing was delivered");
    std::cout << verdict(failed_before) << "\n";
}

static void testShutdownFromCallback()
{
    std::cout << "[33] Domain::shutdown() from a callback ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain domain(983);
    comm::Node node("life_sd_cb", domain, processOnly());
    comm::Node other_node("life_sd_cb2", domain, processOnly());
    std::atomic<int> got{0};
    auto sub = node.createSubscriber<int>("life/sd/cb", [&](const int&) {
        got.fetch_add(1);
        domain.shutdown();
    });
    auto pub = node.createPublisher<int>("life/sd/cb");

    comm::MultiThreadedExecutor exec;
    exec.addNode(node);
    {
        Returns spin_exec([&] { exec.spin(); });
        Returns spin_other([&] { comm::spin(other_node); });
        std::this_thread::sleep_for(30ms);
        pub->publish(1);
        pub->publish(2);
        CHECK(waitFor([&] { return spin_exec.done() && spin_other.done(); }),
              "the executor running the callback and the other node's spin(node) both returned");
        if (!spin_exec.done())
            exec.stop();
        if (!spin_other.done())
            other_node.stop();
    }
    CHECK(got.load() == 1, "one callback ran (" + std::to_string(got.load()) + ")");
    CHECK(!domain.ok(), "the domain is shut down");
    std::cout << verdict(failed_before) << "\n";
}

static void testProcessShutdown()
{
    std::cout << "[34] shutdown(): every domain of the process ... " << std::flush;
    const int failed_before = tests_failed;

    comm::Domain one(984);
    comm::Domain two(985);
    comm::Node a("life_sd_p1", one, processOnly());
    comm::Node b("life_sd_p2", two, processOnly());
    comm::SingleThreadedExecutor exec;
    exec.addNode(b);
    CHECK(comm::ok(), "ok() before");
    {
        Returns spin_a([&] { comm::spin(a); });
        Returns spin_b([&] { exec.spin(); });
        std::this_thread::sleep_for(30ms);
        comm::shutdown();
        CHECK(waitFor([&] { return spin_a.done() && spin_b.done(); }), "both domains' spins returned");
        if (!spin_a.done())
            a.stop();
        if (!spin_b.done())
            exec.stop();
    }
    CHECK(!comm::ok() && !one.ok() && !two.ok(), "nothing is ok() after");

    comm::Domain later(986);
    CHECK(!later.ok(), "nor is a domain created after it");
    std::vector<std::string> said;
    {
        Reports reports(comm::DiagnosticCode::CreatedAfterShutdown);
        comm::Node c("life_sd_p3", later, processOnly());
        said = reports.nodes();
    }
    CHECK(said.size() == 1, "whose nodes are stopped from the start");
    comm::shutdown(); // twice: nothing more happens
    std::cout << verdict(failed_before) << "\n";
}

int main(int argc, char** argv)
{
    // Everything here is about not hanging and not crashing; a hang must not
    // take the whole test run with it.
    std::thread([] {
        std::this_thread::sleep_for(120s);
        std::cerr << "\n  FATAL: lifecycle_test is stuck\n";
        std::_Exit(3);
    }).detach();

    const std::vector<void (*)()> tests = {
        testStopStopsDelivery,
        testPublishedBeforeAddNode,
        testStopWhileSpinning,
        testStopWaitsForCallback,
        testStopFromOwnCallback,
        testRemoveNodeHandsOver,
        testDestroyNodeWhileSpinning,
        testExecutorDestroyedFirst,
        testHandleOutlivesNode,
        testPublisherOutlivesNode,
        testNodeStopStopsPublishers,
        testDestroyNodeWhilePublishing,
        testTopicUsedAgain,
        testPublisherStop,
        testStopFromTwoThreads,
        testHandlesDroppedDuringNodeDestruction,
        testDroppedHandleUnsubscribes,
        testDropWhileSpinning,
        testDropInCallbackWhileNodeMoves,
        testGroupCreatedAfterAddNode,
        testSubscribersComeAndGoUnderLoad,
        testStopUnderOverload,
        testDestroyExecutorWhileSpinning,
        testExecutorOwnThread,
        testStopExecutorFromCallback,
        testScopedNode,
        testStartStoppedAtOnce,
        testSubscriberCount,
        testCallbackForms,
        testDestroyExecutorWhileDropping,
        testDomainShutdown,
        testCreatedAfterShutdown,
        testShutdownFromCallback,
        testProcessShutdown, // last: it shuts down every domain of the process
    };

    std::cout << "===============================================\n";
    std::cout << "  Lifecycle tests\n";
    std::cout << "===============================================\n\n";

    if (argc > 1)
    {
        const int n = std::atoi(argv[1]);
        if (n < 1 || n > static_cast<int>(tests.size()))
        {
            std::cerr << "no such test: " << argv[1] << "\n";
            return 2;
        }
        tests[static_cast<size_t>(n - 1)]();
    }
    else
    {
        for (auto* test : tests)
            test();
    }

    std::cout << "\n===============================================\n";
    std::cout << "  Results: " << tests_passed << " passed, " << tests_failed << " failed\n";
    std::cout << "===============================================\n";
    return tests_failed == 0 ? 0 : 1;
}
