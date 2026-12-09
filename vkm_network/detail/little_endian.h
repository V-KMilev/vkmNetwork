#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Vkm::Network {

/**
 * @brief Read the unsigned integer at @p at, least significant byte first on every machine.
 *
 * @tparam T  The integer's type, whose size is the number of bytes read.
 * @param  at The first byte. The caller has checked that the others are there.
 * @return The integer.
 */
template <typename T>
constexpr T readLittleEndian(const uint8_t* at) {
    static_assert(std::is_unsigned_v<T>, "a little-endian read is of an unsigned integer");
    T value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) value |= static_cast<T>(static_cast<T>(at[i]) << (8 * i));
    return value;
}

/**
 * @brief Write @p value at @p at, least significant byte first on every machine.
 *
 * @tparam T     The integer's type, whose size is the number of bytes written.
 * @param  at    The first byte, with room for sizeof(T).
 * @param  value Any value of @p T.
 */
template <typename T>
constexpr void writeLittleEndian(uint8_t* at, T value) {
    static_assert(std::is_unsigned_v<T>, "a little-endian write is of an unsigned integer");
    for (size_t i = 0; i < sizeof(T); ++i) at[i] = static_cast<uint8_t>(value >> (8 * i));
}

} // namespace Vkm::Network
