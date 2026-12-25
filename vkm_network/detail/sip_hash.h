#pragma once

#include <cstddef>
#include <cstdint>

namespace Vkm::Network {

/**
 * @brief The SipHash-2-4 of @p size bytes, with the 128-bit key (@p k0, @p k1).
 *
 * Without the key, one result says nothing about another. An unkeyed hash cannot replace it, because whoever picks the input can steer it.
 *
 * @param k0   Bytes 0 to 7 of the key, as SipHash reads them.
 * @param k1   Bytes 8 to 15.
 * @param data The bytes to hash.
 * @param size How many bytes, which may be zero.
 * @return The 64-bit tag.
 */
uint64_t sipHash24(uint64_t k0, uint64_t k1, const uint8_t* data, size_t size);

} // namespace Vkm::Network
