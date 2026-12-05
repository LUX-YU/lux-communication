#include <chrono>
#include <thread>
#include <random>
#include <atomic>
#include <iostream>
#include <iomanip>
#include <vector>
#include <mutex>
#include <functional>

// Assume the following headers provide Domain, Node, TimeOrderedExecutor,
// Publisher, Subscriber, ImuStampedS, ImageStampedS, timestamp utilities, etc.
#include <lux/communication/Node.hpp>
#include "lux/communication/builtin_msgs/sensor_msgs/imu_stamped.st.h"
#include "lux/communication/builtin_msgs/sensor_msgs/image_stamped.st.h"
#include "lux/communication/builtin_msgs/common_msgs/timestamp.st.h"
#include <lux/communication/executor/TimeOrderedExecutor.hpp>

namespace comm = lux::communication;

static comm::NodeOptions intraOpts()
{
    return {.reach = lux::communication::Reach::Process};
}

static std::atomic<bool> g_running{true}; // control when publishing threads stop
static std::atomic<uint64_t> g_delivered{0}; // callbacks invoked during the current run

// Function that runs a single test with a given time_offset for a period and counts out-of-order events
void run_test_with_offset(std::chrono::nanoseconds offset,
                          uint64_t test_duration_ms,
                          std::atomic<uint64_t> &imu_out_of_order_count,
                          std::atomic<uint64_t> &cam_out_of_order_count)
{
    // 1) Create Domain / Node
    comm::Domain domain(0);
    comm::Node node("test_node", domain, intraOpts());

    // 2) Create TimeOrderedExecutor with a delay window
    auto timeExec = std::make_shared<lux::communication::TimeOrderedExecutor>(offset);
    // Add the node's default callback group to the executor
    timeExec->addNode(node);

    // 3) Create publishers (IMU / Camera)
    auto pub_imu = node.createPublisher<lux::communication::builtin_msgs::sensor_msgs::ImuStampedS>("/imu");
    auto pub_cam = node.createPublisher<lux::communication::builtin_msgs::sensor_msgs::ImageStampedS>("/camera");

    // 4) Stats variables
    std::atomic<uint64_t> last_imu_ts(0);
    std::atomic<uint64_t> last_cam_ts(0);

    // Counters for out-of-order events
    imu_out_of_order_count = 0;
    cam_out_of_order_count = 0;

    // 5) Create subscriber for IMU
    auto sub_imu = node.createSubscriber<lux::communication::builtin_msgs::sensor_msgs::ImuStampedS>(
        "/imu",
        [&](const std::shared_ptr<lux::communication::builtin_msgs::sensor_msgs::ImuStampedS> msg)
        {
            uint64_t t = lux::communication::builtin_msgs::common_msgs::timestamp_to_ns(msg->timestamp);
            g_delivered.fetch_add(1, std::memory_order_relaxed);
            uint64_t prev = last_imu_ts.load(std::memory_order_acquire);
            if (t < prev) {
                imu_out_of_order_count.fetch_add(1, std::memory_order_relaxed);
            }
            last_imu_ts.store(t, std::memory_order_release);
        }
    );

    // 6) Create subscriber for camera
    auto sub_cam = node.createSubscriber<lux::communication::builtin_msgs::sensor_msgs::ImageStampedS>(
        "/camera",
        [&](const std::shared_ptr<lux::communication::builtin_msgs::sensor_msgs::ImageStampedS> msg)
        {
            uint64_t t = lux::communication::builtin_msgs::common_msgs::timestamp_to_ns(msg->timestamp);
            g_delivered.fetch_add(1, std::memory_order_relaxed);
            uint64_t prev = last_cam_ts.load(std::memory_order_acquire);
            if (t < prev) {
                cam_out_of_order_count.fetch_add(1, std::memory_order_relaxed);
            }
            last_cam_ts.store(t, std::memory_order_release);
        }
    );

    // 7) Start two publishing threads: IMU (100Hz with jitter) / Camera (30Hz with jitter)
    g_running.store(true);

    std::thread t_imu([&]{
        std::mt19937 rng(std::random_device{}());
        // Random jitter: 0-5ms
        std::uniform_int_distribution<int> jitter(0, 5000);

        while(g_running.load())
        {
            // Build ImuStampedS
            lux::communication::builtin_msgs::sensor_msgs::ImuStampedS imu;
            auto now = std::chrono::system_clock::now();
            auto ns  = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            lux::communication::builtin_msgs::common_msgs::timestamp_from_ns(imu.timestamp, ns);

            // Publish
            pub_imu->publish(imu);

            // Sleep about 10ms (100Hz)
            int extra_us = jitter(rng); // 0-5000 microseconds (~0-5ms)
            std::this_thread::sleep_for(std::chrono::milliseconds(10) + std::chrono::microseconds(extra_us));
        }
    });

    std::thread t_cam([&]{
        std::mt19937 rng(std::random_device{}());
        // Random jitter: 0-8ms
        std::uniform_int_distribution<int> jitter(0, 8000);

        while(g_running.load())
        {
            lux::communication::builtin_msgs::sensor_msgs::ImageStampedS img;
            auto now = std::chrono::system_clock::now();
            auto ns  = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            lux::communication::builtin_msgs::common_msgs::timestamp_from_ns(img.timestamp, ns);

            pub_cam->publish(img);

            // Sleep about 33ms (~30Hz)
            int extra_us = jitter(rng); // 0~8000
            std::this_thread::sleep_for(std::chrono::milliseconds(33) + std::chrono::microseconds(extra_us));
        }
    });

    // 8) Start TimeOrderedExecutor spin in another thread
    std::thread t_exec([&]{
        timeExec->spin();
    });

    // 9) Let the test run for test_duration_ms
    std::this_thread::sleep_for(std::chrono::milliseconds(test_duration_ms));

    // 10) Stop
    g_running.store(false);
    node.stop();       // notify Node
    timeExec->stop();   // stop Executor

    // Wait for publishing threads and spin thread to exit
    t_imu.join();
    t_cam.join();
    t_exec.join();
}

// ── Which messages have a time of their own (MessageTraits.hpp: TimedMessage) ──

namespace timed_test
{
    struct Plain
    {
        int x;
    };

    /// Through the type of its member timestamp, as every built-in stamped message.
    struct Stamped
    {
        lux::communication::builtin_msgs::common_msgs::TimestampS timestamp;
        int x;
    };

    /// A time of its own.
    struct Own
    {
        uint64_t at;
        int      order;
    };
    constexpr uint64_t lux_message_time(const Own& m) { return m.at; }

    /// A timestamp type of its own, as a member called timestamp.
    struct Clock
    {
        uint64_t ns;
    };
    constexpr uint64_t lux_message_time(const Clock& c) { return c.ns; }
    struct WithClock
    {
        Clock timestamp;
    };
}

static_assert(!comm::TimedMessage<timed_test::Plain>, "no time: ordered by when it is taken");
static_assert(comm::TimedMessage<timed_test::Stamped>, "a TimestampS timestamp");
static_assert(comm::TimedMessage<lux::communication::builtin_msgs::sensor_msgs::ImuStampedS>, "built-in stamped");
static_assert(comm::TimedMessage<lux::communication::builtin_msgs::sensor_msgs::ImageStampedS>, "built-in stamped");
static_assert(comm::TimedMessage<timed_test::Own> && comm::TimedMessage<timed_test::WithClock>, "user types");
static_assert(comm::messageTime(timed_test::Stamped{{2, 5}, 0}) == 2'000'000'005, "seconds and nanoseconds");
static_assert(comm::messageTime(timed_test::Own{42, 0}) == 42, "its own");
static_assert(comm::messageTime(timed_test::WithClock{{7}}) == 7, "its member's");

static uint64_t systemNowNs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}

/// Runs the executor on a thread of its own and records what it delivers.
struct OwnTimeRig
{
    comm::Domain domain{0};
    comm::Node node{"own_time", domain, intraOpts()};
    comm::TimeOrderedExecutor exec;
    std::mutex mutex;
    std::vector<int> order;
    std::shared_ptr<comm::Subscriber<timed_test::Own>> sub;
    std::shared_ptr<comm::Publisher<timed_test::Own>> pub;

    template <typename... Args>
    explicit OwnTimeRig(Args&&... args) : exec(std::forward<Args>(args)...)
    {
        exec.addNode(node);
        sub = node.createSubscriber<timed_test::Own>("/own_time", [this](const timed_test::Own& m) {
            std::lock_guard<std::mutex> lock(mutex);
            order.push_back(m.order);
        });
        pub = node.createPublisher<timed_test::Own>("/own_time");
        exec.start();
    }
    ~OwnTimeRig()
    {
        exec.stop();
        exec.join();
        exec.removeNode(node);
    }
    std::vector<int> delivered()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return order;
    }
    bool waitFor(size_t n, std::chrono::milliseconds limit)
    {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (delivered().size() < n && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        return delivered().size() >= n;
    }
};

static bool report(const char* what, bool ok, const std::vector<int>& order)
{
    std::cout << "[" << what << "] " << (ok ? "OK" : "FAIL") << ": delivered";
    for (int o : order)
        std::cout << " " << o;
    std::cout << std::endl;
    return ok;
}

constexpr uint64_t kMs = 1'000'000ull;

/// A type with a time of its own is ordered by it: three published out of
/// order within the delay come out in order.  Nothing published after them
/// is needed: they go once the clock has passed their time and the delay.
static bool testOwnTime()
{
    OwnTimeRig rig(std::chrono::milliseconds{50});
    const uint64_t base = systemNowNs();
    const auto t0 = std::chrono::steady_clock::now();
    rig.pub->publish(timed_test::Own{base + 3 * kMs, 3});
    rig.pub->publish(timed_test::Own{base + 1 * kMs, 1});
    rig.pub->publish(timed_test::Own{base + 2 * kMs, 2});
    const bool all = rig.waitFor(3, std::chrono::milliseconds{2000});
    const auto took = std::chrono::steady_clock::now() - t0;
    const auto order = rig.delivered();
    return report("own time, nothing after", all && order == std::vector<int>{1, 2, 3} &&
                                                 took >= std::chrono::milliseconds{45},
                  order);
}

/// setTimeOffset() from another thread while it spins; to 0 with messages held.
static bool testOffsetChanged()
{
    OwnTimeRig rig(std::chrono::seconds{10});
    const uint64_t base = systemNowNs();
    rig.pub->publish(timed_test::Own{base + 2 * kMs, 2});
    rig.pub->publish(timed_test::Own{base + 1 * kMs, 1});
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    const bool held = rig.delivered().empty();
    rig.exec.setTimeOffset(std::chrono::nanoseconds{0});
    const bool all = rig.waitFor(2, std::chrono::milliseconds{2000});
    const auto order = rig.delivered();
    return report("offset changed to 0 while holding", held && all && order == std::vector<int>{1, 2}, order);
}

/// A time far ahead (another machine's clock, a bad stamp) does not flush
/// the others: they still wait for their own time and the delay.
static bool testFutureStamp()
{
    OwnTimeRig rig(std::chrono::milliseconds{50});
    const uint64_t base = systemNowNs();
    rig.pub->publish(timed_test::Own{base + 3'600'000 * kMs, 99}); // an hour ahead
    rig.pub->publish(timed_test::Own{base + 30 * kMs, 2});
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    rig.pub->publish(timed_test::Own{base + 10 * kMs, 1});
    rig.waitFor(2, std::chrono::milliseconds{2000});
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    const auto order = rig.delivered();
    return report("a stamp an hour ahead", order == std::vector<int>{1, 2}, order);
}

#ifndef LUX_TEST_OLD_API
/// One older than what was delivered already is dropped (as
/// message_filters::TimeSequencer does), and counted.
static bool testLate()
{
    OwnTimeRig rig(std::chrono::milliseconds{20});
    const uint64_t base = systemNowNs();
    rig.pub->publish(timed_test::Own{base, 1});
    rig.waitFor(1, std::chrono::milliseconds{2000});
    rig.pub->publish(timed_test::Own{base - 1000 * kMs, 0}); // a second older
    rig.pub->publish(timed_test::Own{base + 1 * kMs, 2});
    rig.waitFor(2, std::chrono::milliseconds{2000});
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    const auto order = rig.delivered();
    const bool ok = order == std::vector<int>{1, 2} && rig.exec.lateMessageCount() == 1;
    std::cout << "  late messages counted: " << rig.exec.lateMessageCount() << "\n";
    return report("late one dropped", ok, order);
}

/// A clock of one's own (a recording played back).  Played again from the
/// start, its time goes back: what comes then is not taken for late.
static bool testOwnClock()
{
    std::atomic<uint64_t> now{1000 * 1000 * kMs};
    OwnTimeRig rig(std::chrono::milliseconds{10}, [&] { return std::chrono::nanoseconds{now.load()}; });
    const uint64_t first = now.load();
    rig.pub->publish(timed_test::Own{first + 2 * kMs, 2});
    rig.pub->publish(timed_test::Own{first + 1 * kMs, 1});
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    const bool waits_for_its_clock = rig.delivered().empty();
    now = first + 20 * kMs;
    rig.waitFor(2, std::chrono::milliseconds{2000});

    now = 10 * 1000 * kMs; // played again from the start
    rig.pub->publish(timed_test::Own{now.load() + 1 * kMs, 3});
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    now = now.load() + 20 * kMs;
    rig.waitFor(3, std::chrono::milliseconds{2000});
    const auto order = rig.delivered();
    return report("a clock of one's own, going back", waits_for_its_clock && order == std::vector<int>{1, 2, 3} &&
                                                          rig.exec.lateMessageCount() == 0,
                  order);
}
#endif

int main()
{
    // Test several offset values (0, 5ms, 20ms, 50ms, ...)
    // Run each for 10 seconds and log the results
    const uint64_t test_duration_ms = 10'000; // 10 seconds
    bool failed = !testOwnTime();
    failed = !testOffsetChanged() || failed;
    failed = !testFutureStamp() || failed;
#ifndef LUX_TEST_OLD_API
    failed = !testLate() || failed;
    failed = !testOwnClock() || failed;
#endif
    for (auto offset_ms : {0, 5, 20, 50})
    {
        // Convert to nanoseconds
        auto offset_ns = std::chrono::milliseconds(offset_ms);

        std::atomic<uint64_t> imu_out_of_order = 0;
        std::atomic<uint64_t> cam_out_of_order = 0;

        // Run the test
        g_delivered.store(0);
        run_test_with_offset(offset_ns, test_duration_ms, imu_out_of_order, cam_out_of_order);

        std::cout << "[Test Offset = " << offset_ms << " ms]"
                  << " delivered=" << g_delivered.load()
                  << " IMU out_of_order=" << imu_out_of_order
                  << " Camera out_of_order=" << cam_out_of_order
                  << std::endl;

        // "Nothing out of order" is trivially true when nothing is delivered.
        // ~130 messages/s are published; a healthy run delivers hundreds.
        if (g_delivered.load() < 100)
        {
            std::cout << "FAIL: only " << g_delivered.load() << " messages were delivered" << std::endl;
            failed = true;
        }
    }

    return failed ? 1 : 0;
}
