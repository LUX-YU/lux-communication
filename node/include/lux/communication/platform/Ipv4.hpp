#pragma once
/// IPv4 addresses and endpoints: the one representation of a network address
/// in the library, from the options a user sets down to the socket calls.
#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace lux::communication::platform
{
    /// An IPv4 address.  The bytes are in network order, as written:
    /// 192.168.1.10 is {192, 168, 1, 10}.  Default: 0.0.0.0 ("any").
    struct Ipv4Address
    {
        std::array<uint8_t, 4> bytes{};

        constexpr Ipv4Address() = default;
        constexpr Ipv4Address(uint8_t a, uint8_t b, uint8_t c, uint8_t d) : bytes{a, b, c, d} {}

        /// 0.0.0.0: every interface (binding), the system's choice (sending).
        static constexpr Ipv4Address any() { return {}; }
        /// 127.0.0.1
        static constexpr Ipv4Address loopback() { return {127, 0, 0, 1}; }

        constexpr bool isAny() const { return bytes == std::array<uint8_t, 4>{}; }
        /// Anywhere in 127.0.0.0/8.
        constexpr bool isLoopback() const { return bytes[0] == 127; }
        /// Anywhere in 224.0.0.0/4.
        constexpr bool isMulticast() const { return (bytes[0] & 0xF0) == 0xE0; }

        /// "a.b.c.d", each part a decimal number 0..255.  nullopt otherwise.
        static constexpr std::optional<Ipv4Address> parse(std::string_view text)
        {
            Ipv4Address out;
            for (size_t i = 0; i < 4; ++i)
            {
                if (i > 0)
                {
                    if (text.empty() || text.front() != '.')
                        return std::nullopt;
                    text.remove_prefix(1);
                }
                unsigned value = 0;
                size_t digits = 0;
                while (digits < text.size() && digits < 4 && text[digits] >= '0' && text[digits] <= '9')
                    value = value * 10 + static_cast<unsigned>(text[digits++] - '0');
                if (digits == 0 || digits > 3 || value > 255)
                    return std::nullopt;
                out.bytes[i] = static_cast<uint8_t>(value);
                text.remove_prefix(digits);
            }
            if (!text.empty())
                return std::nullopt;
            return out;
        }

        std::string toString() const
        {
            std::string s;
            for (size_t i = 0; i < 4; ++i)
            {
                if (i > 0)
                    s += '.';
                s += std::to_string(bytes[i]);
            }
            return s;
        }

        constexpr bool operator==(const Ipv4Address &) const = default;
        constexpr auto operator<=>(const Ipv4Address &) const = default;
    };

    /// An IPv4 address and a port.  Port 0: none (binding: any free one).
    struct Ipv4Endpoint
    {
        Ipv4Address addr;
        uint16_t port = 0;

        /// "a.b.c.d:port", the port 1..65535.  nullopt otherwise.
        static constexpr std::optional<Ipv4Endpoint> parse(std::string_view text)
        {
            const auto colon = text.rfind(':');
            if (colon == std::string_view::npos)
                return std::nullopt;
            const auto addr = Ipv4Address::parse(text.substr(0, colon));
            if (!addr)
                return std::nullopt;

            const std::string_view digits = text.substr(colon + 1);
            if (digits.empty() || digits.size() > 5)
                return std::nullopt;
            unsigned port = 0;
            for (const char c : digits)
            {
                if (c < '0' || c > '9')
                    return std::nullopt;
                port = port * 10 + static_cast<unsigned>(c - '0');
            }
            if (port == 0 || port > 65535)
                return std::nullopt;
            return Ipv4Endpoint{*addr, static_cast<uint16_t>(port)};
        }

        std::string toString() const { return addr.toString() + ":" + std::to_string(port); }

        constexpr bool operator==(const Ipv4Endpoint &) const = default;
        constexpr auto operator<=>(const Ipv4Endpoint &) const = default;
    };

    static_assert(Ipv4Address::parse("192.168.1.10") == Ipv4Address{192, 168, 1, 10});
    static_assert(!Ipv4Address::parse("1.2.3") && !Ipv4Address::parse("1.2.3.256") &&
                  !Ipv4Address::parse("1.2.3.4.") && !Ipv4Address::parse("1..3.4") &&
                  !Ipv4Address::parse("0001.2.3.4"));
    static_assert(Ipv4Endpoint::parse("10.0.0.1:9000") == Ipv4Endpoint{{10, 0, 0, 1}, 9000});
    static_assert(!Ipv4Endpoint::parse("10.0.0.1:0") && !Ipv4Endpoint::parse("10.0.0.1:65536") &&
                  !Ipv4Endpoint::parse(":9000") && !Ipv4Endpoint::parse("host:9000"));

} // namespace lux::communication::platform
