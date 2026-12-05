/**
 * @file public_headers_test.cpp
 * @brief What a user of the library sees: every public header compiles with
 *        the public include path alone (this program is built without the
 *        private one), and what they declare is enough to use the library —
 *        a node, a publisher, a subscriber, each of the four executors,
 *        shutdown().
 *
 * all_public_headers.hpp is written by CMake: one #include per header under
 * node/include.  A public header that includes a private one stops this
 * program from compiling.
 */
#include "all_public_headers.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

namespace comm = lux::communication;
using namespace std::chrono_literals;

namespace
{
    int failures = 0;

    void check(bool ok, const char* what)
    {
        if (!ok)
        {
            ++failures;
            std::cerr << "  FAIL: " << what << "\n";
        }
    }

    struct Reading
    {
        int    seq;
        double value;
    };

    /// Publish three messages to a subscriber served by @p exec, with the calls
    /// a user's own loop would make.
    template <typename Executor>
    void roundTrip(const char* name, Executor& exec, size_t domain_id)
    {
        comm::Domain domain(domain_id);
        comm::NodeOptions opts;
        opts.reach = comm::Reach::Process;
        comm::Node node("public_headers", domain, opts);

        std::atomic<int> got{0};
        auto sub = node.createSubscriber<Reading>("public/headers", [&](const Reading&) { got.fetch_add(1); });
        auto pub = node.createPublisher<Reading>("public/headers");

        check(exec.addNode(node), name);
        for (int i = 0; i < 3; ++i)
            pub->publish(Reading{i, 0.5 * i});
        const auto until = std::chrono::steady_clock::now() + 2s;
        while (got.load() < 3 && std::chrono::steady_clock::now() < until)
            exec.spinOnce(10ms);
        check(got.load() == 3, name);
        exec.removeNode(node);
    }
}

int main()
{
    {
        comm::SingleThreadedExecutor exec;
        roundTrip("SingleThreadedExecutor", exec, 870);
    }
    {
        comm::MultiThreadedExecutor exec(2);
        roundTrip("MultiThreadedExecutor", exec, 871);
    }
    {
        comm::SeqOrderedExecutor exec;
        roundTrip("SeqOrderedExecutor", exec, 872);
        check(exec.heldCount() == 0, "SeqOrderedExecutor: nothing left waiting");
        (void)exec.stats();
    }
    {
        comm::TimeOrderedExecutor exec;
        roundTrip("TimeOrderedExecutor", exec, 873);
        check(exec.lateMessageCount() == 0, "TimeOrderedExecutor: nothing late");
    }

    // A callback group of the user's own, a node lent to an executor, and the end.
    {
        comm::Domain domain(874);
        comm::NodeOptions opts;
        opts.reach = comm::Reach::Process;
        comm::Node node("public_headers_end", domain, opts);
        comm::CallbackGroup group(node, comm::CallbackGroupType::Reentrant);
        std::atomic<int> got{0};
        auto sub = node.createSubscriber<Reading>("public/headers/end", [&](std::shared_ptr<Reading>) { got.fetch_add(1); },
                                                  group);
        auto pub = node.createPublisher<Reading>("public/headers/end");

        std::thread spinner([&] { comm::spin(node); });
        pub->publish(Reading{1, 1.0});
        const auto until = std::chrono::steady_clock::now() + 2s;
        while (got.load() < 1 && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(1ms);
        check(got.load() == 1, "spin(node) delivers");
        check(comm::ok() && domain.ok(), "ok() before shutdown()");
        comm::shutdown();
        spinner.join(); // spin(node) returned
        check(!comm::ok() && !domain.ok(), "not ok() after shutdown()");
    }

    std::cout << (failures == 0 ? "public_headers_test: all passed\n" : "public_headers_test: FAILED\n");
    return failures == 0 ? 0 : 1;
}
