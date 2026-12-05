#pragma once
/// TokenBucket — token-bucket rate limiter for Publisher bandwidth control
/// (PublisherQoS::bandwidth_limit).
///
/// Every thread that publishes through the publisher consumes from it; the
/// mutex makes refill and consume one step.  A message larger than the bucket
/// goes once the bucket is full and leaves it in debt, so the rate holds on
/// average and no message waits for more than the bucket can hold.

#include <cstddef>
#include <chrono>
#include <mutex>

#include <lux/communication/visibility.h>

namespace lux::communication {

class LUX_COMMUNICATION_PUBLIC TokenBucket {
public:
    /// @param rate   Token refill rate (bytes/sec).
    /// @param burst  Bucket capacity (max burst bytes).  0 = use rate (1 s burst).
    TokenBucket(size_t rate, size_t burst = 0);

    /// Try to consume @p bytes tokens without blocking.
    /// @return true if tokens available and consumed; false otherwise.
    bool tryConsume(size_t bytes);

    /// Block until enough tokens are available, then consume — at most
    /// (burst + what is owed) / rate.
    void waitAndConsume(size_t bytes);

    size_t rate()  const { return rate_; }
    size_t burst() const { return burst_; }

private:
    void refill();
    /// What @p bytes needs in the bucket before it may go.
    double needed(size_t bytes) const;

    size_t rate_;
    size_t burst_;
    double tokens_;
    std::chrono::steady_clock::time_point last_refill_;
    std::mutex mutex_;
};

} // namespace lux::communication
