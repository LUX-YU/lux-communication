/**
 * @file message_transport_test.cpp
 * @brief The built-in messages from one process to another, through the node
 *        API, in each way they can travel: as the structs they are, as
 *        protobuf, as flatbuffers.
 *
 * What encoding_test settles with toy encodings — which one two endpoints
 * pick — is taken as given here.  This is about the real ones: that a
 * message arrives as it was sent, whichever of them carries it, over shared
 * memory and over sockets.
 *
 * The other process is this executable again, as the publisher: a stream of
 * stamped IMU samples (small, fixed size) and one of stamped images (large,
 * dynamic).  Each message says which one of the stream it is, and what is in
 * it follows from that, so the receiver can tell a damaged one.
 *
 *   1  one machine, no format registered: the structs travel as they are
 *   2  one machine, a format asked for by the subscriber (once per format)
 *   3  between machines (loopback sockets), each format
 *   4  between machines, publisher has both, subscriber one
 *   5  between machines, nothing in common: not connected
 *   6  between machines, no format registered: the structs travel as they are when both ends are built alike
 *   7  a publisher of the protobuf class, a subscriber of the struct
 *
 * This is the one test that needs everything: the messages, the formats, and
 * what carries them.  It lives with the formats because they are what it is
 * about; the library that carries the messages is tested without them.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <lux/communication/Node.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>

#ifdef LUX_HAVE_CODEC_PROTOBUF
#include <lux/communication/codec/protobuf.hpp>
#include <lux/communication/builtin_msgs/sensor_msgs/imu_stamped.pb_conv.h>
#endif
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
#include <lux/communication/codec/flatbuffers.hpp>
#endif

#include "samples.hpp"

namespace comm = lux::communication;
namespace codec = lux::communication::codec;
using namespace std::chrono_literals;
using namespace test_samples;
using std::chrono::milliseconds;

#ifdef LUX_HAVE_CODEC_PROTOBUF
// A protobuf class that is published as it is goes by its protobuf name.
LUX_COMMUNICATION_MESSAGE_NAME(lux::communication::builtin_msgs::sensor_msgs::ImuStamped,
                               "lux.communication.builtin_msgs.sensor_msgs.ImuStamped");
#endif

namespace
{
    // The formats, by names that are there whether the build has them or not.
#ifdef LUX_HAVE_CODEC_PROTOBUF
    constexpr bool          kHaveProtobuf = true;
    constexpr codec::Format kProtobuf     = codec::kProtobuf;
#else
    constexpr bool          kHaveProtobuf = false;
    constexpr codec::Format kProtobuf     = codec::Format::None;
#endif
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
    constexpr bool          kHaveFlatbuffers = true;
    constexpr codec::Format kFlatbuffers     = codec::kFlatbuffers;
#else
    constexpr bool          kHaveFlatbuffers = false;
    constexpr codec::Format kFlatbuffers     = codec::Format::None;
#endif

    // ── The two streams ─────────────────────────────────────────────────────

    constexpr auto kImuPeriod = 5ms;
    constexpr int  kImagesEvery = 4; // one image per so many IMU samples

    sm::ImuStampedS imuNumber(uint64_t n)
    {
        sm::ImuStampedS msg{sampleTimestamp(), sampleImu()};
        msg.timestamp.secs = n;
        msg.imu.angular_velocity = sampleVec(static_cast<double>(n % 97 + 1));
        return msg;
    }
    /// 320 x 240 x 3: more than a datagram carries, so between machines it
    /// goes by TCP.
    sm::ImageStampedS imageNumber(uint64_t n)
    {
        sm::ImageStampedS msg{sampleTimestamp(), sampleImage(static_cast<int>(n % 251), 1, 320, 240, 3)};
        msg.timestamp.secs = n;
        return msg;
    }

    bool overNetwork(int scenario) { return scenario >= 30; }
    std::string imuTopic(int scenario) { return "msgs/" + std::to_string(scenario) + "/imu"; }
    std::string imageTopic(int scenario) { return "msgs/" + std::to_string(scenario) + "/image"; }
    size_t domainFor(int scenario) { return 5500 + static_cast<size_t>(scenario); }

    comm::NodeOptions nodeOptions(int scenario)
    {
        comm::NodeOptions opts;
        opts.reach = overNetwork(scenario) ? comm::Reach::Network : comm::Reach::Machine;
        if (overNetwork(scenario))
            opts.network = comm::NodeOptions::Network::loopbackForTesting(); // the network path between two processes of this machine
        return opts;
    }

    /// Registers the formats named — 'p' protobuf, 'f' flatbuffers — in that
    /// order, which is the order of preference.  False when the build does
    /// not have one of them.
    bool registerFormats(const std::string& which)
    {
        for (const char c : which)
        {
            if (c == 'p')
            {
#ifdef LUX_HAVE_CODEC_PROTOBUF
                codec::registerProtobuf();
#else
                return false;
#endif
            }
            else if (c == 'f')
            {
#ifdef LUX_HAVE_CODEC_FLATBUFFERS
                codec::registerFlatbuffers();
#else
                return false;
#endif
            }
        }
        return true;
    }

    // ── The publisher process ───────────────────────────────────────────────

    /// Exit code: 0, or 20 when it was told to expect no subscriber and found one.
    int publishStructs(int scenario, bool expect_none, milliseconds duration)
    {
        comm::Domain domain(domainFor(scenario));
        comm::Node node("msg_pub", domain, nodeOptions(scenario));
        auto imu_pub = node.createPublisher<sm::ImuStampedS>(imuTopic(scenario));
        auto image_pub = node.createPublisher<sm::ImageStampedS>(imageTopic(scenario));

        bool found = false;
        const auto until = std::chrono::steady_clock::now() + duration;
        for (uint64_t n = 1; std::chrono::steady_clock::now() < until; ++n)
        {
            imu_pub->publish(imuNumber(n));
            if (n % kImagesEvery == 0)
                image_pub->publish(imageNumber(n));
            found = found || imu_pub->interProcessSubscriberCount() != 0 ||
                    image_pub->interProcessSubscriberCount() != 0;
            std::this_thread::sleep_for(kImuPeriod);
        }
        return expect_none && found ? 20 : 0;
    }

#ifdef LUX_HAVE_CODEC_PROTOBUF
    /// The IMU stream published as the protobuf class, by a program that
    /// does not use the structs at all.
    int publishProtobufClass(int scenario, milliseconds duration)
    {
        // The class is its own protobuf encoding: said once, like any other.
        codec::registerProtobuf();
        codec::bindProtobuf<sm::ImuStamped>("lux.communication.builtin_msgs.sensor_msgs.ImuStamped");

        comm::Domain domain(domainFor(scenario));
        comm::Node node("msg_pub", domain, nodeOptions(scenario));
        auto pub = node.createPublisher<sm::ImuStamped>(imuTopic(scenario));
        const auto until = std::chrono::steady_clock::now() + duration;
        for (uint64_t n = 1; std::chrono::steady_clock::now() < until; ++n)
        {
            sm::ImuStamped msg;
            codec::protobuf::toWire(imuNumber(n), msg);
            pub->publish(msg);
            std::this_thread::sleep_for(kImuPeriod);
        }
        return 0;
    }
#endif

    int childMain(const std::string& role, int scenario, int ms)
    {
        // "structs:<formats>": the two streams, with those formats registered in that order.
        if (role.rfind("structs:", 0) == 0)
        {
            if (!registerFormats(role.substr(8)))
                return 4;
            return publishStructs(scenario, /*expect_none=*/scenario == 50, milliseconds{ms});
        }
#ifdef LUX_HAVE_CODEC_PROTOBUF
        if (role == "pbclass")
            return publishProtobufClass(scenario, milliseconds{ms});
#endif
        return 2;
    }

    // ── The subscriber side ─────────────────────────────────────────────────

    struct Stream
    {
        std::atomic<int> received{0};
        std::atomic<int> damaged{0};
        std::atomic<int> out_of_order{0};
        uint64_t last = 0;
    };

    struct Result
    {
        int imu = 0, imu_bad = 0;
        int image = 0, image_bad = 0;
        int child_rc = -1;

        bool sound() const { return imu_bad == 0 && image_bad == 0; }
        std::string summary() const
        {
            return std::to_string(imu) + " IMU samples, " + std::to_string(image) + " images" +
                   (sound() ? "" : "; " + std::to_string(imu_bad + image_bad) + " DAMAGED or out of order");
        }
    };

    int runChild(const std::string& exe, const std::string& role, int scenario, int ms)
    {
        std::string cmd = "\"" + exe + "\" " + role + " " + std::to_string(scenario) + " " + std::to_string(ms);
#ifdef _WIN32
        cmd = "\"" + cmd + "\""; // cmd.exe strips one outer pair of quotes
#endif
        return std::system(cmd.c_str());
    }

    /// Listen to the two streams of @p scenario, accepting @p formats (empty:
    /// whatever this process has), while the publisher process @p role runs.
    Result listen(const std::string& exe, const std::string& role, int scenario,
                  const std::vector<codec::Format>& formats)
    {

        Stream imu, image;
        Result result;
        {
            comm::Domain domain(domainFor(scenario));
            comm::Node node("msg_sub", domain, nodeOptions(scenario));
            comm::SubscriberOptions opts;
            opts.encodings = formats;

            auto note = [](Stream& s, uint64_t n, bool intact)
            {
                s.received.fetch_add(1);
                if (!intact)
                    s.damaged.fetch_add(1);
                if (n <= s.last)
                    s.out_of_order.fetch_add(1);
                s.last = n;
            };
            auto imu_sub = node.createSubscriber<sm::ImuStampedS>(
                imuTopic(scenario),
                [&](std::shared_ptr<sm::ImuStampedS> m)
                { note(imu, m->timestamp.secs, same(*m, imuNumber(m->timestamp.secs))); },
                opts);
            auto image_sub = node.createSubscriber<sm::ImageStampedS>(
                imageTopic(scenario),
                [&](std::shared_ptr<sm::ImageStampedS> m)
                { note(image, m->timestamp.secs, same(*m, imageNumber(m->timestamp.secs))); },
                opts);

            comm::SingleThreadedExecutor exec;
            exec.addNode(node);
            std::thread spin([&] { exec.spin(); });
            result.child_rc = runChild(exe, role, scenario, 1800);
            std::this_thread::sleep_for(100ms);
            exec.stop();
            spin.join();
        }

        result.imu = imu.received.load();
        result.imu_bad = imu.damaged.load() + imu.out_of_order.load();
        result.image = image.received.load();
        result.image_bad = image.damaged.load() + image.out_of_order.load();
        return result;
    }

    int failures = 0;

    void report(bool ok, const std::string& detail)
    {
        std::cout << (ok ? "OK" : "FAILED") << "  (" << detail << ")\n";
        if (!ok)
            ++failures;
    }

    /// Most of what was published in 1.8 s has to be there (the processes
    /// take a moment to find each other; datagrams may be lost).
    bool arrived(const Result& r, bool imu_only = false)
    {
        return r.sound() && r.imu >= 100 && (imu_only || r.image >= 25);
    }
    bool nothing(const Result& r) { return r.imu == 0 && r.image == 0; }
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
    std::cout << "Built-in messages between processes\n";

    // This process has every format the build has; its subscribers say
    // which of them they accept.
    const bool have_protobuf = kHaveProtobuf, have_flatbuffers = kHaveFlatbuffers;
    registerFormats(std::string(have_flatbuffers ? "f" : "") + (have_protobuf ? "p" : ""));

    // Scenario numbers below 30 are on one machine, from 30 on over sockets.
    {
        std::cout << "[1] one machine, no format registered ... " << std::flush;
        const Result r = listen(exe, "structs:", 1, {});
        report(arrived(r), r.summary());
    }
    if (have_protobuf)
    {
        std::cout << "[2p] one machine, protobuf asked for ... " << std::flush;
        const Result r = listen(exe, "structs:p", 2, {kProtobuf});
        report(arrived(r), r.summary());
    }
    if (have_flatbuffers)
    {
        std::cout << "[2f] one machine, flatbuffers asked for ... " << std::flush;
        const Result r = listen(exe, "structs:f", 3, {kFlatbuffers});
        report(arrived(r), r.summary());
    }
    if (have_protobuf)
    {
        std::cout << "[3p] between machines, protobuf ... " << std::flush;
        const Result r = listen(exe, "structs:p", 31, {kProtobuf});
        report(arrived(r), r.summary());
    }
    if (have_flatbuffers)
    {
        std::cout << "[3f] between machines, flatbuffers ... " << std::flush;
        const Result r = listen(exe, "structs:f", 32, {kFlatbuffers});
        report(arrived(r), r.summary());
    }
    if (have_protobuf && have_flatbuffers)
    {
        std::cout << "[4] between machines, publisher has both, subscriber one ... " << std::flush;
        const Result p = listen(exe, "structs:fp", 40, {kProtobuf});
        const Result f = listen(exe, "structs:pf", 41, {kFlatbuffers});
        report(arrived(p) && arrived(f), p.summary() + "; " + f.summary());

        std::cout << "[5] between machines, nothing in common ... " << std::flush;
        const Result r = listen(exe, "structs:f", 50, {kProtobuf});
        report(nothing(r) && r.child_rc == 0, r.summary() + "; publisher process exit code " + std::to_string(r.child_rc));
    }
    {
        std::cout << "[6] between machines, no format registered, built alike ... " << std::flush;
        // The subscriber has every format; the publisher only the structs themselves.
        const Result r = listen(exe, "structs:", 60, {});
        report(arrived(r), r.summary());
    }
#ifdef LUX_HAVE_CODEC_PROTOBUF
    {
        std::cout << "[7] publisher of the protobuf class, subscriber of the struct ... " << std::flush;
        const Result r = listen(exe, "pbclass", 7, {});
        report(arrived(r, /*imu_only=*/true), r.summary());
    }
#endif

    std::cout << (failures == 0 ? "\nAll tests passed!\n" : "\nFAILED\n");
    return failures == 0 ? 0 : 1;
}
