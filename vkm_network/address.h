#pragma once

#include <cstdint>
#include <string>

namespace Vkm::Network {

/// An IPv4 host and a port, in host byte order.
struct Address {
    uint32_t ipv4 = 0;  ///< 0x7F000001 is 127.0.0.1.
    uint16_t port = 0;

    /// False for the null address, which lacks a host or a port.
    explicit operator bool() const { return ipv4 != 0 && port != 0; }

    bool operator==(const Address& other) const {
        return ipv4 == other.ipv4 && port == other.port;
    }
    bool operator!=(const Address& other) const { return !(*this == other); }

    /**
     * @brief Find the address that "host:port" names, or "host" with @p fallbackPort.
     *
     * A host that is a name is looked up by the system, which blocks, possibly for seconds.
     *
     * @param text         "host" or "host:port".
     * @param fallbackPort Used when @p text has no port.
     * @return The null address when @p text names no place, or when Winsock would not start, which is logged once.
     */
    static Address resolve(const std::string& text, uint16_t fallbackPort = 0);

    /**
     * @brief Read a port: 1 to 65535, in decimal digits and nothing else.
     *
     * @param text The digits.
     * @param port Set only when this returns true.
     * @return Whether @p text is a port.
     */
    static bool parsePort(const std::string& text, uint16_t& port);

    /// Such as "127.0.0.1:27015".
    std::string toString() const;
};

} // namespace Vkm::Network
