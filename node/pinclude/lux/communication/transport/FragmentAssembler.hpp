#pragma once
#include <cstdint>
#include <chrono>
#include <optional>
#include <unordered_map>
#include <vector>

#include <lux/communication/transport/FragmentHeader.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::transport
{
    /// Reassembles fragmented UDP messages from individual datagrams.
    ///
    /// Thread-safety: **not** thread-safe. Intended to be called from a single
    /// IO thread (the Reactor thread).
    class LUX_COMMUNICATION_PUBLIC FragmentAssembler
    {
    public:
        /// @param timeout  Max time to wait for all fragments of a group.
        explicit FragmentAssembler(
            std::chrono::milliseconds timeout = std::chrono::milliseconds{kFragmentTimeoutMs});

        ~FragmentAssembler();

        /// A fully reassembled message (FrameHeader + serialized payload).
        struct CompleteMessage
        {
            std::vector<uint8_t> data;
            uint64_t topic_hash;
        };

        /// Feed one received fragment.
        /// If this fragment completes a group, the assembled message is returned.
        /// Otherwise returns std::nullopt.
        ///
        /// The header is what a stranger on the network wrote: a fragment
        /// that does not add up (sizes, counts and @p len must agree the way
        /// UdpTransportWriter makes them) is counted and dropped, and nothing is
        /// stored for it.
        ///
        /// @param sender  Who the datagram came from.  Every sender numbers
        ///                its messages by itself, so two of them on one topic
        ///                use the same group ids; this keeps them apart.
        std::optional<CompleteMessage> feed(const FragmentHeader &frag_hdr,
                                            const void *payload, size_t len,
                                            uint64_t sender = 0);

        /// Garbage-collect incomplete groups that have exceeded the timeout.
        /// Should be called periodically (e.g. every 100 ms).
        void gc();

        /// Statistics.
        struct Stats
        {
            uint64_t complete_messages = 0;
            uint64_t timed_out_groups = 0;
            uint64_t duplicate_fragments = 0;
            uint64_t pending_groups = 0;
            uint64_t malformed_fragments = 0; ///< dropped: the header did not add up
            uint64_t evicted_groups = 0;      ///< given up to stay within kMaxPendingFragmentBytes
            uint64_t pending_bytes = 0;       ///< held for messages that are not complete yet
        };
        Stats stats() const;


    private:
        struct FragmentGroup
        {
            std::vector<uint8_t> buffer; // pre-allocated to total_msg_size
            std::vector<bool> received;  // which fragments have arrived
            uint16_t total_fragments = 0;
            uint16_t received_count = 0;
            uint32_t total_msg_size = 0;
            uint64_t topic_hash = 0;
            std::chrono::steady_clock::time_point created_at;
        };

        struct GroupKey
        {
            uint64_t sender;
            uint64_t topic_hash;
            uint32_t group_id;
            bool operator==(const GroupKey &) const = default;
        };

        struct GroupKeyHash
        {
            size_t operator()(const GroupKey &k) const
            {
                size_t h = std::hash<uint64_t>{}(k.sender);
                h = h * 1099511628211ull ^ std::hash<uint64_t>{}(k.topic_hash);
                h = h * 1099511628211ull ^ std::hash<uint32_t>{}(k.group_id);
                return h;
            }
        };

        using GroupMap = std::unordered_map<GroupKey, FragmentGroup, GroupKeyHash>;

        /// Give up unfinished messages until @p bytes more, for a message of
        /// @p topic_hash, fit within kMaxPendingFragmentBytes: each time the
        /// oldest of the topic that holds the most (the new message counted
        /// with its own).
        void makeRoom(uint64_t topic_hash, size_t bytes);
        /// Erase a group and what it counted for.
        GroupMap::iterator erase(GroupMap::iterator it);

        GroupMap groups_;
        size_t   pending_bytes_ = 0; ///< sum of the groups' total_msg_size
        std::unordered_map<uint64_t, size_t> topic_bytes_; ///< the same, per topic (those that hold any)
        std::chrono::milliseconds timeout_;

        uint64_t stat_complete_ = 0;
        uint64_t stat_timed_out_ = 0;
        uint64_t stat_duplicates_ = 0;
        uint64_t stat_malformed_ = 0;
        uint64_t stat_evicted_ = 0;
    };

} // namespace lux::communication::transport
