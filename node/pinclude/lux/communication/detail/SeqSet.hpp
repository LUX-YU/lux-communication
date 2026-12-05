#pragma once
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>

namespace lux::communication
{
    /// The numbers an executor that delivers in sequence must step over:
    /// added by whoever drops a numbered message, taken out as the executor
    /// passes them.
    ///
    /// One bit per number, in pages, from the lowest number still of
    /// interest.  A long queue dropped at once comes back in no useful
    /// order — the queue hands it out one publishing thread after another,
    /// each from its own part of the range — and a bit costs the same
    /// wherever it lands.  A page whose numbers are all in keeps only its
    /// count, so drops the executor does not pass for a while (it is not
    /// spinning) cost a few bytes per page, not a bit each.
    class SeqSet
    {
    public:
        /// Numbers below the last answer of skipFrom() have been passed:
        /// adding one does nothing.
        void insert(uint64_t seq)
        {
            if (seq < floor_)
                return;
            const uint64_t page = seq / kPageSize;
            if (pages_.empty())
                first_page_ = page;
            for (; page < first_page_; --first_page_)
                pages_.emplace_front();
            while (page - first_page_ >= pages_.size())
                pages_.emplace_back();

            Page& p = pages_[static_cast<size_t>(page - first_page_)];
            if (p.full())
                return;
            if (!p.bits)
                p.bits = std::make_unique<Bits>();
            uint64_t& word = (*p.bits)[(seq % kPageSize) / 64];
            const uint64_t bit = uint64_t{1} << (seq % 64);
            if (word & bit)
                return;
            word |= bit;
            ++count_;
            if (++p.count == kPageSize)
                p.bits.reset(); // all in: the count says so
        }

        /// The first number >= @p seq that is not in the set.
        /// Forgets everything below the answer.
        uint64_t skipFrom(uint64_t seq)
        {
            if (seq < floor_)
                return seq; // below everything kept
            forgetBelow(seq);
            while (!pages_.empty() && first_page_ == seq / kPageSize)
            {
                const Page& p = pages_.front();
                if (p.full())
                    seq = (first_page_ + 1) * kPageSize;
                else if (!p.bits)
                    break;
                else
                {
                    const uint64_t word = (*p.bits)[(seq % kPageSize) / 64];
                    const int run = std::countr_one(word >> (seq % 64));
                    if (run == 0)
                        break;
                    seq += static_cast<uint64_t>(run); // to the end of the word at most
                }
                forgetBelow(seq);
            }
            return seq;
        }

        bool   empty() const { return count_ == 0; }
        size_t size() const { return count_; }

    private:
        static constexpr uint64_t kPageSize = 32768; // numbers per page: 4 KiB of bits
        using Bits = std::array<uint64_t, kPageSize / 64>;

        struct Page
        {
            std::unique_ptr<Bits> bits; ///< null when none or all of the numbers are in
            uint32_t count = 0;
            bool full() const { return count == kPageSize; }
        };

        /// Takes out every number below @p seq (which is >= floor_).
        void forgetBelow(uint64_t seq)
        {
            const uint64_t page = seq / kPageSize;
            while (!pages_.empty() && first_page_ < page)
            {
                count_ -= pages_.front().count;
                pages_.pop_front();
                ++first_page_;
            }

            // Within the page of seq, only the bits from the last floor on
            // can be set.  A full page is never left part way: skipFrom()
            // goes on to its end.
            if (!pages_.empty() && first_page_ == page && pages_.front().bits)
            {
                Page& p = pages_.front();
                Bits& bits = *p.bits;
                const uint64_t base = page * kPageSize;
                const uint64_t from = floor_ > base ? floor_ - base : 0;
                const uint64_t to = seq - base;
                for (uint64_t i = from / 64; i * 64 < to; ++i)
                {
                    uint64_t mask = ~uint64_t{0};
                    if (i == from / 64)
                        mask &= ~uint64_t{0} << (from % 64);
                    if (i == to / 64)
                        mask &= (uint64_t{1} << (to % 64)) - 1;
                    const uint64_t hit = bits[i] & mask;
                    bits[i] &= ~hit;
                    const auto n = static_cast<uint32_t>(std::popcount(hit));
                    p.count -= n;
                    count_ -= n;
                }
                if (p.count == 0)
                    p.bits.reset();
            }

            floor_ = seq;
            if (count_ == 0)
                pages_.clear();
        }

        std::deque<Page> pages_;  ///< pages_[k] holds numbers from (first_page_ + k) * kPageSize
        uint64_t first_page_ = 0;
        uint64_t floor_ = 0;      ///< everything below it has been passed
        size_t   count_ = 0;
    };
} // namespace lux::communication
