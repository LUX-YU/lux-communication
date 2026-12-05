#pragma once
/// Errors from creating / opening shared-memory objects.
///
/// The library does not throw: anything that can fail returns
/// ShmResult<T> (lux::cxx::expected), and the caller decides what a failure
/// means.  That matters most for NotFound, which is routine — a subscriber
/// that starts first looks for a ring its publisher has not created yet.
#include <cstdint>
#include <lux/cxx/compile_time/expected.hpp>

namespace lux::communication {

enum class ShmError : uint8_t {
    NotFound,         ///< The segment does not exist (yet).
    InvalidHeader,    ///< It exists but is not (or not yet) a valid object of this kind.
    SizeMismatch,     ///< Its header describes more than the segment holds.
    InvalidArgument,  ///< The requested geometry is unusable (see the factory's contract).
    MapFailed,        ///< The segment could not be created or mapped.
    Timeout,          ///< The creator never finished initialising it.
    NoSpace,          ///< Not enough shared memory left for it (Linux: /dev/shm is full).
};

constexpr const char* toString(ShmError e) noexcept
{
    switch (e) {
    case ShmError::NotFound:        return "segment not found";
    case ShmError::InvalidHeader:   return "invalid or uninitialised header";
    case ShmError::SizeMismatch:    return "the segment is smaller than its header says";
    case ShmError::InvalidArgument: return "invalid argument";
    case ShmError::MapFailed:       return "could not create or map the segment";
    case ShmError::NoSpace:         return "not enough shared memory left";
    case ShmError::Timeout:         return "timed out waiting for initialisation";
    }
    return "unknown error";
}

template <typename T>
using ShmResult = lux::cxx::expected<T, ShmError>;

/// Shorthand for returning an error from a function that returns ShmResult<T>.
inline lux::cxx::unexpected<ShmError> shmFailure(ShmError e) noexcept
{
    return lux::cxx::unexpected<ShmError>(e);
}

} // namespace lux::communication
