#pragma once

#include <cstdint>

namespace Vkm::Network {

/**
 * @brief Whether @p a comes after @p b, though 16-bit sequences wrap.
 *
 * Past half the space apart, older is the safe reading; exactly half apart, neither is newer.
 *
 * @param a A sequence.
 * @param b The one to compare it against.
 * @return True when @p a is the later of the two.
 */
constexpr bool isNewerSequence(uint16_t a, uint16_t b) {
    constexpr uint16_t HALF = 0x8000;
    return (a > b && a - b < HALF) || (b > a && b - a > HALF);
}

/// The sequence after @p sequence, stepping over zero, which a packet and a message alike keep for "none".
constexpr uint16_t sequenceAfter(uint16_t sequence) {
    const uint16_t next = static_cast<uint16_t>(sequence + 1);
    return next == 0 ? 1 : next;
}

} // namespace Vkm::Network
