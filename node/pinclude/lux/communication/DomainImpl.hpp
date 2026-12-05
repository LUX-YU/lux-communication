#pragma once
/// Domain::Impl — what a domain holds: its topics, and the nodes created in
/// it (for shutdown()).  The library reaches it through detail::implOf().

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <lux/communication/Domain.hpp>
#include <lux/communication/detail/Access.hpp>

namespace lux::communication
{
    class Node;

    struct Domain::Impl
    {
        explicit Impl(size_t id) : id_(id) {}

        /// A node of the domain comes (false: the domain is shut down, and
        /// the node is not counted) and goes.  leave() waits for a
        /// shutdown() that is stopping the nodes.
        bool join(Node& node);
        void leave(Node& node);

        /// False once shutdown() has been called — the domain's, or the process's.
        bool ok() const;

        using TopicKey = std::pair<std::string, lux::cxx::basic_type_info>;

        struct KeyHash
        {
            size_t operator()(const TopicKey& key) const
            {
                const size_t h1 = std::hash<std::string>{}(key.first);
                const size_t h2 = key.second.hash();
                return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
            }
        };

        const size_t id_;

        std::mutex mutex_;
        std::unordered_map<TopicKey, std::weak_ptr<TopicBase>, KeyHash> topics_;
        size_t     sweep_at_ = 16; ///< table size at which expired entries are next swept

        std::atomic<bool>       shut_down_{false};
        std::mutex              nodes_mutex_;
        std::condition_variable nodes_cv_;
        std::vector<Node*>      nodes_;        ///< nodes_mutex_
        size_t                  stopping_ = 0; ///< shutdown() calls stopping nodes; nodes_mutex_
    };
}
