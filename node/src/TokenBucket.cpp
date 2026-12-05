#include <lux/communication/TokenBucket.hpp>

#include <algorithm>
#include <cmath>
#include <thread>

namespace lux::communication
{
    TokenBucket::TokenBucket(size_t rate, size_t burst)
        : rate_(rate), burst_(burst ? burst : rate), tokens_(static_cast<double>(burst_)), last_refill_(std::chrono::steady_clock::now())
    {
    }

    double TokenBucket::needed(size_t bytes) const
    {
        // A message larger than the bucket goes once the bucket is full, and
        // leaves it in debt: the rate holds on average, and nothing waits for
        // more tokens than the bucket can hold.
        return std::min(static_cast<double>(bytes), static_cast<double>(burst_));
    }

    bool TokenBucket::tryConsume(size_t bytes)
    {
        std::lock_guard lock(mutex_);
        refill();
        if (tokens_ < needed(bytes))
            return false;
        tokens_ -= static_cast<double>(bytes);
        return true;
    }

    void TokenBucket::waitAndConsume(size_t bytes)
    {
        for (;;)
        {
            std::chrono::microseconds wait;
            {
                std::lock_guard lock(mutex_);
                refill();
                const double need = needed(bytes);
                if (tokens_ >= need)
                {
                    tokens_ -= static_cast<double>(bytes);
                    return;
                }
                const double seconds = (need - tokens_) / static_cast<double>(rate_);
                wait = std::chrono::microseconds(static_cast<int64_t>(std::ceil(seconds * 1e6)));
            }
            // Without the lock: other threads publishing through the same
            // publisher find out for themselves how long they wait.
            std::this_thread::sleep_for(std::max(wait, std::chrono::microseconds{10}));
        }
    }

    void TokenBucket::refill()
    {
        auto now = std::chrono::steady_clock::now();
        double elapsed_sec = std::chrono::duration<double>(now - last_refill_).count();
        last_refill_ = now;
        tokens_ = std::min(
            static_cast<double>(burst_), tokens_ + elapsed_sec * static_cast<double>(rate_)
        );
    }

} // namespace lux::communication
