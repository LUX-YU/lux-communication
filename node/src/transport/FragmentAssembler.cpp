#include "lux/communication/transport/FragmentAssembler.hpp"
#include "lux/communication/transport/NetConstants.hpp"

#include <algorithm>
#include <cstring>

namespace lux::communication::transport
{
    namespace
    {
        /// How many payload bytes fragment @p seq of a @p total_size message
        /// carries, the way UdpTransportWriter cuts it: full fragments, then
        /// what is left.
        size_t fragmentLength(uint32_t total_size, uint16_t total_fragments, uint16_t seq)
        {
            if (seq + 1u < total_fragments)
                return kMaxFragPayload;
            return total_size - static_cast<size_t>(total_fragments - 1u) * kMaxFragPayload;
        }

        /// Whether @p fh, with @p len bytes behind it, can be a fragment that
        /// UdpTransportWriter made.  Everything the header says comes from the
        /// network and is used to size and index memory, so all of it is
        /// checked against the one thing we can count ourselves: @p len.
        bool wellFormed(const FragmentHeader &fh, size_t len)
        {
            if (fh.frag_magic != kFragmentMagic)
                return false;
            if (fh.total_msg_size == 0 || fh.total_msg_size > kMaxFragmentedMsgSize)
                return false;

            const uint32_t expected_fragments = (fh.total_msg_size + kMaxFragPayload - 1) / kMaxFragPayload;
            if (fh.total_fragments != expected_fragments || fh.seq_in_group >= fh.total_fragments)
                return false;

            return len == fragmentLength(fh.total_msg_size, fh.total_fragments, fh.seq_in_group);
        }
    }

    FragmentAssembler::FragmentAssembler(std::chrono::milliseconds timeout)
        : timeout_(timeout) {}

    FragmentAssembler::~FragmentAssembler() = default;

    std::optional<FragmentAssembler::CompleteMessage>
    FragmentAssembler::feed(const FragmentHeader &fh, const void *payload, size_t len, uint64_t sender)
    {
        if (!wellFormed(fh, len))
        {
            ++stat_malformed_;
            return std::nullopt;
        }

        const GroupKey key{sender, fh.topic_hash, fh.group_id};
        auto it = groups_.find(key);

        if (it == groups_.end())
        {
            // First fragment of a new group.
            makeRoom(fh.topic_hash, fh.total_msg_size);

            FragmentGroup grp;
            grp.total_fragments = fh.total_fragments;
            grp.total_msg_size = fh.total_msg_size;
            grp.topic_hash = fh.topic_hash;
            grp.buffer.resize(fh.total_msg_size);
            grp.received.resize(fh.total_fragments, false);
            grp.created_at = std::chrono::steady_clock::now();
            pending_bytes_ += fh.total_msg_size;
            topic_bytes_[fh.topic_hash] += fh.total_msg_size;
            it = groups_.emplace(key, std::move(grp)).first;
        }

        auto &grp = it->second;

        // The same group, described differently: not the message we are
        // collecting.
        if (fh.total_fragments != grp.total_fragments || fh.total_msg_size != grp.total_msg_size)
        {
            ++stat_malformed_;
            return std::nullopt;
        }

        if (grp.received[fh.seq_in_group])
        {
            ++stat_duplicates_;
            return std::nullopt;
        }

        // wellFormed() made sure the fragment ends within the message.
        const size_t offset = static_cast<size_t>(fh.seq_in_group) * kMaxFragPayload;
        std::memcpy(grp.buffer.data() + offset, payload, len);

        grp.received[fh.seq_in_group] = true;
        ++grp.received_count;

        if (grp.received_count < grp.total_fragments)
            return std::nullopt;

        CompleteMessage msg;
        msg.data = std::move(grp.buffer);
        msg.topic_hash = grp.topic_hash;
        erase(it);
        ++stat_complete_;
        return msg;
    }

    void FragmentAssembler::makeRoom(uint64_t topic_hash, size_t bytes)
    {
        while (!groups_.empty() && pending_bytes_ + bytes > kMaxPendingFragmentBytes)
        {
            // Which topic gives way: the one that holds the most.  (Few
            // topics, and this is the rare path: looked for, not kept sorted.)
            uint64_t worst = 0;
            size_t most = 0;
            for (const auto &[topic, held] : topic_bytes_)
            {
                const size_t with_new = held + (topic == topic_hash ? bytes : 0);
                if (with_new > most)
                {
                    most = with_new;
                    worst = topic;
                }
            }

            auto oldest = groups_.end();
            for (auto it = groups_.begin(); it != groups_.end(); ++it)
                if (it->second.topic_hash == worst &&
                    (oldest == groups_.end() || it->second.created_at < oldest->second.created_at))
                    oldest = it;
            if (oldest == groups_.end())
                break; // (cannot be: every topic counted holds a group)
            erase(oldest);
            ++stat_evicted_;
        }
    }

    FragmentAssembler::GroupMap::iterator FragmentAssembler::erase(GroupMap::iterator it)
    {
        pending_bytes_ -= it->second.total_msg_size;
        if (auto held = topic_bytes_.find(it->second.topic_hash); held != topic_bytes_.end())
        {
            held->second -= it->second.total_msg_size;
            if (held->second == 0)
                topic_bytes_.erase(held);
        }
        return groups_.erase(it);
    }

    void FragmentAssembler::gc()
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = groups_.begin(); it != groups_.end();)
        {
            if (now - it->second.created_at > timeout_)
            {
                ++stat_timed_out_;
                it = erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    FragmentAssembler::Stats FragmentAssembler::stats() const
    {
        Stats s;
        s.complete_messages = stat_complete_;
        s.timed_out_groups = stat_timed_out_;
        s.duplicate_fragments = stat_duplicates_;
        s.pending_groups = groups_.size();
        s.malformed_fragments = stat_malformed_;
        s.evicted_groups = stat_evicted_;
        s.pending_bytes = pending_bytes_;
        return s;
    }

} // namespace lux::communication::transport
