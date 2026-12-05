#pragma once
#include <cstdint>
#include <lux/communication/visibility.h>

namespace lux::communication::platform
{
    /// A monotonic (steady) clock timestamp in nanoseconds.
    LUX_COMMUNICATION_PUBLIC uint64_t steadyNowNs();
} // namespace lux::communication::platform
