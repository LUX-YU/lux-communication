/// The examples of node/README.md, as code that is compiled and run: an
/// example that stops compiling, or stops doing what it says, fails here
/// instead of misleading a reader.  Built like a user's program — the
/// public headers only.
///
/// Each function is one example of the README, taken as it stands there;
/// where the README's ends in a spin() that never returns, the function
/// drives the executor for a moment instead.  Change them together.
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>

#include <lux/communication/Node.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/codec/Registry.hpp>
#include <lux/communication/executor/MultiThreadedExecutor.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>
#include <lux/communication/executor/TimeOrderedExecutor.hpp>

#ifndef _WIN32
#include <pthread.h>
#endif

namespace comm = lux::communication;
using namespace std::chrono_literals;

namespace
{
    int failures = 0;

    void check(bool ok, const char* what)
    {
        std::cout << (ok ? "  ok    " : "  FAIL  ") << what << "\n";
        if (!ok)
            ++failures;
    }

    template <typename Done>
    bool waitFor(Done&& done)
    {
        const auto until = std::chrono::steady_clock::now() + 3s;
        while (!done() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(1ms);
        return done();
    }

    // ── "最小示例" ──
    void quickStart()
    {
        std::atomic<int> received{0};

        // 1. 创建节点（使用默认 Domain）
        comm::Node node("my_node");

        // 2. 创建 Publisher 和 Subscriber
        auto pub = node.createPublisher<int>("/counter");
        auto sub = node.createSubscriber<int>("/counter",
            [&](const int& value) {
                (void)value;
                received.fetch_add(1);
            });

        // 3. 创建 Executor 并驱动回调
        comm::SingleThreadedExecutor executor;
        executor.addNode(node);
        executor.start();              // 回调在执行器自己的线程上执行

        // 4. 发布消息
        for (int i = 0; i < 10; ++i)
            pub->publish(i);

        check(waitFor([&] { return received.load() == 10; }), "quick start: ten published, ten received");
    }   // 5. 没有要手工收尾的

    // ── "回调组" ──
    void callbackGroups(comm::Domain& domain)
    {
        std::atomic<int> parallel{0}, serial{0};

        comm::Node node("cg_node", domain);

        // MutuallyExclusive 组：组内回调严格串行执行（默认行为）
        comm::CallbackGroup exclusive_group(node, comm::CallbackGroupType::MutuallyExclusive);

        // Reentrant 组：组内回调允许并发执行
        comm::CallbackGroup reentrant_group(node, comm::CallbackGroupType::Reentrant);

        auto pub = node.createPublisher<int>("data");

        // 将 Subscriber 关联到指定的回调组
        auto sub1 = node.createSubscriber<int>("data",
            [&](const int&) { parallel.fetch_add(1); },
            reentrant_group);

        auto sub2 = node.createSubscriber<int>("data",
            [&](const int&) { parallel.fetch_add(1); },
            reentrant_group);

        auto sub3 = node.createSubscriber<int>("data",
            [&](const int&) { serial.fetch_add(1); },
            exclusive_group);

        comm::MultiThreadedExecutor exec(4);
        exec.addNode(node);
        exec.start(); // (the README's ends in exec.spin())

        for (int i = 0; i < 20; ++i)
            pub->publish(i);
        check(waitFor([&] { return parallel.load() == 40 && serial.load() == 20; }),
              "callback groups: every subscriber of both groups gets every message");
    }

    // ── "选项" ──  Compiled, not run: it goes on a network of its own choosing.
    struct Image { int width = 0, height = 0; };

    [[maybe_unused]] void options()
    {
        auto on_image = [](const Image&) {};

        comm::NodeOptions node_opts;
        node_opts.reach = comm::Reach::Network;
        node_opts.network.local_address = comm::platform::Ipv4Address{192, 168, 1, 10};   // 多网卡时选一块
        comm::Node node("camera", comm::Domain::defaultDomain(), node_opts);

        comm::PublisherOptions pub_opts;
        pub_opts.qos.reliability       = comm::Reliability::Reliable;
        pub_opts.qos.max_blocking_time = std::chrono::milliseconds{500};
        pub_opts.shm.ring_slot_size    = 4 * 1024 * 1024;     // 一张图放得进一个槽位
        pub_opts.shm.pool_size         = 256 * 1024 * 1024;
        auto pub = node.createPublisher<Image>("camera/image", pub_opts);

        comm::SubscriberOptions sub_opts;
        sub_opts.qos.keep_last = 1;                           // 只要最新的
        auto sub = node.createSubscriber<Image>("camera/image", on_image, sub_opts);
    }

    // ── "完整示例：多传感器融合" ──
    struct ImuData   { double ax, ay, az, gx, gy, gz; uint64_t timestamp_ns; };
    struct CameraFrame { int width, height; uint64_t timestamp_ns; /* pixels... */ };
    struct FusedOutput { double x, y, z, roll, pitch, yaw; };

    // 消息自己的时间（纳秒，执行器的时钟——默认系统时钟）：TimeOrderedExecutor 按它排序。
    constexpr uint64_t lux_message_time(const ImuData& m)     { return m.timestamp_ns; }
    constexpr uint64_t lux_message_time(const CameraFrame& m) { return m.timestamp_ns; }

    static_assert(comm::TimedMessage<ImuData> && comm::TimedMessage<CameraFrame>,
                  "the example's messages say their own time: that is what the executor orders by");

    void sensorFusion()
    {
        std::atomic<int> imu_seen{0}, cam_seen{0};
        comm::Domain domain(1);

        // ── 传感器节点 ──
        comm::Node imu_node("imu", domain);
        comm::Node cam_node("camera", domain);

        auto imu_pub  = imu_node.createPublisher<ImuData>("/sensor/imu");          // BestEffort：不等跟不上的
        auto cam_pub  = cam_node.createPublisher<CameraFrame>("/sensor/camera");

        // ── 融合节点 ──
        comm::Node fusion_node("fusion", domain);

        comm::SubscriberOptions sub_opts;
        sub_opts.qos.keep_last = 1;                              // 只要最新的
        sub_opts.qos.deadline  = std::chrono::milliseconds{50};
        sub_opts.qos.on_deadline_missed = []() {
            std::cerr << "Sensor timeout!\n";
        };

        auto imu_sub = fusion_node.createSubscriber<ImuData>("/sensor/imu",
            [&](const ImuData& d) {
                (void)d; // IMU 预积分...
                imu_seen.fetch_add(1);
            },
            sub_opts);

        auto cam_sub = fusion_node.createSubscriber<CameraFrame>("/sensor/camera",
            [&](std::shared_ptr<CameraFrame> frame) {
                (void)frame; // 视觉特征提取...
                cam_seen.fetch_add(1);
            },
            sub_opts);

        // ── 输出节点 ──
        auto fused_pub = fusion_node.createPublisher<FusedOutput>("/fusion/output");

        // ── 按时间戳排序执行 ──
        comm::TimeOrderedExecutor executor(std::chrono::milliseconds{20});
        executor.addNode(fusion_node);
        executor.start();

        // ... 传感器线程发布数据 ...
        const auto now_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        imu_pub->publish(ImuData{0, 0, 9.8, 0, 0, 0, now_ns});
        cam_pub->publish(CameraFrame{640, 480, now_ns});
        check(waitFor([&] { return imu_seen.load() == 1 && cam_seen.load() == 1; }),
              "sensor fusion: both sensors' messages are delivered, by their own time");

        // 清理（都可以省略：离开作用域时各自的析构函数会做同样的事）
        executor.stop();
        executor.join();
        imu_node.stop();
        cam_node.stop();
        fusion_node.stop();
    }

    // ── "自己的格式" ──
    struct MyMsg { int value = 0; };
    namespace codec = lux::communication::codec;

    constexpr codec::Format kMine = codec::Format::User;

    size_t mySize (const MyMsg&) { return sizeof(int); }
    bool   myWrite(const MyMsg& m, void* dst, size_t size) { return size == sizeof(int) && std::memcpy(dst, &m.value, size); }
    bool   myRead (MyMsg& m, const void* bytes, size_t size) { return size == sizeof(int) && std::memcpy(&m.value, bytes, size); }

    void ownFormat()
    {
        codec::registerFormat(kMine, "mine");                      // 名字用在诊断信息里
        codec::bind<MyMsg>(lux::communication::messageName<MyMsg>(), codec::Codec{
            codec::EncodingId(kMine, /*指纹*/ 1),
            &codec::Typed<MyMsg>::measure<&mySize>,
            &codec::Typed<MyMsg>::write<&myWrite>,
            &codec::Typed<MyMsg>::read<&myRead>});

        const auto bound = codec::boundCodecs<MyMsg>(lux::communication::messageName<MyMsg>());
        check(bound.size() == 1 && bound[0].id.format() == kMine, "a format of one's own: registered and bound");
    }

    // ── "收到信号时退出" ──  Compiled, not run: it ends the process's domains.
    [[maybe_unused]] void shutdownOnSignal()
    {
#ifdef _WIN32
        // Windows 的 SIGINT 处理函数本来就在系统为它新建的线程上运行
        std::signal(SIGINT, [](int) { comm::shutdown(); });
#else
        // 在创建任何线程之前屏蔽，之后的线程（包括库的）都继承；信号只由下面这个线程收
        sigset_t sigs;
        sigemptyset(&sigs);
        sigaddset(&sigs, SIGINT);
        sigaddset(&sigs, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
        std::thread([sigs] {
            int sig = 0;
            sigwait(&sigs, &sig);
            comm::shutdown();
        }).detach();
#endif

        comm::Node node("app");
        // ...
        comm::spin(node);   // Ctrl-C 之后返回
    }
} // namespace

int main()
{
    std::cout << "The examples of node/README.md\n";
    quickStart();
    {
        comm::Domain domain(2);
        callbackGroups(domain);
    }
    sensorFusion();
    ownFormat();
    std::cout << (failures == 0 ? "readme_examples_test: all passed\n" : "readme_examples_test: FAILED\n");
    return failures == 0 ? 0 : 1;
}
