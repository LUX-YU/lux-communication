#pragma once
/// Small helpers shared by the tests.
#include <cstdio>
#include <cstdlib>
#include <utility>

#include <lux/communication/ShmError.hpp>

/// Unwrap a factory result the test cannot continue without.
template <typename T>
T expectOk(lux::communication::ShmResult<T> result)
{
    if (!result)
    {
        std::fprintf(stderr, "\n  FATAL: setup failed: %s\n",
                     lux::communication::toString(result.error()));
        std::abort();
    }
    return std::move(*result);
}
