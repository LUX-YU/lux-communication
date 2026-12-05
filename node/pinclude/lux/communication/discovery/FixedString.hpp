#pragma once
/// The fixed-size name fields of the discovery packet and the registry.

#include <cstddef>
#include <cstring>
#include <string>

namespace lux::communication::discovery
{
    /// @p src into @p dst, cut to N - 1 characters; the rest of @p dst is zero.
    template <size_t N>
    void copyFixed(char (&dst)[N], const std::string &src)
    {
        std::memset(dst, 0, N);
        std::memcpy(dst, src.data(), src.size() < N - 1 ? src.size() : N - 1);
    }

    /// What @p src holds, up to its first zero — or all of it: it comes from
    /// another process or machine, and its terminator is not taken on trust.
    template <size_t N>
    std::string readFixed(const char (&src)[N])
    {
        const void *zero = std::memchr(src, 0, N);
        return std::string(src, zero ? static_cast<const char *>(zero) - src : N);
    }
} // namespace lux::communication::discovery
