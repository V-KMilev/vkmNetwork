#pragma once

#include <cstdint>

namespace Vkm::Network {

constexpr uint16_t MOST_AHEAD = 0x7FFF;  ///< How far one sequence may be ahead of another and still read as the newer.

/**
 * @brief Whether the 16-bit sequence @p a comes after @p b, although the numbers wrap.
 *
 * Two sequences more than half the space apart are read across the wrap. At exactly half, neither is newer.
 *
 * @param a A sequence.
 * @param b The sequence to compare it with.
 * @return True when @p a is the later of the two.
 */
constexpr bool isNewerSequence(uint16_t a, uint16_t b) {
    constexpr uint16_t HALF = MOST_AHEAD + 1;
    return (a > b && a - b < HALF) || (b > a && b - a > HALF);
}

/**
 * @brief The sequence after @p sequence.
 *
 * It skips zero, which packets and messages keep for "none".
 */
constexpr uint16_t sequenceAfter(uint16_t sequence) {
    const uint16_t next = static_cast<uint16_t>(sequence + 1);
    return next == 0 ? 1 : next;
}

} // namespace Vkm::Network
