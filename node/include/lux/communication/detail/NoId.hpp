#pragma once
#include <cstddef>
#include <limits>

namespace lux::communication::detail
{
    /// "In no list": the id an object has in a set it does not belong to.
    inline constexpr size_t kNoId = std::numeric_limits<size_t>::max();
}
