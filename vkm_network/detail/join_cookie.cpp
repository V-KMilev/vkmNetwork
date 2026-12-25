#include "vkm_network/detail/join_cookie.h"

#include <random>

#include "vkm_network/address.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/sip_hash.h"

namespace Vkm::Network {

uint64_t drawToken() {
    std::random_device device;
    uint64_t token = 0;
    while (token == 0) token = (static_cast<uint64_t>(device()) << 32) | static_cast<uint64_t>(device());
    return token;
}

JoinCookie::JoinCookie()
    : m_k0(drawToken())
    , m_k1(drawToken())
{}

void JoinCookie::advance(float seconds) {
    // Keeps the number of windows inside a uint64_t. Not std::min (docs/how-it-works.md, "The same bits on every machine").
    const double most = 2.0 * WINDOW_SECONDS;
    m_seconds += seconds > most ? most : seconds;
}

uint64_t JoinCookie::issue(const Address& to) const {
    return forWindow(to, window());
}

bool JoinCookie::accepts(const Address& from, uint64_t token) const {
    const uint64_t now = window();
    return token == forWindow(from, now) || (now > 0 && token == forWindow(from, now - 1));
}

uint64_t JoinCookie::window() const {
    return static_cast<uint64_t>(m_seconds / WINDOW_SECONDS);
}

uint64_t JoinCookie::forWindow(const Address& address, uint64_t window) const {
    uint8_t message[14];
    writeLittleEndian(&message[0], address.ipv4);
    writeLittleEndian(&message[4], address.port);
    writeLittleEndian(&message[6], window);
    return sipHash24(m_k0, m_k1, message, sizeof(message));
}

} // namespace Vkm::Network
