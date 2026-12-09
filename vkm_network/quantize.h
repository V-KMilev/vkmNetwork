#pragma once

#include <cstdint>

#include <glm/ext/quaternion_float.hpp>

namespace Vkm::Network {

class BitReader;
class BitWriter;

/**
 * @brief The code for @p value in [-@p range, @p range], @p width bits wide, with zero exact.
 *
 * Past the range a value is clamped; NaN is zero.
 *
 * @param value Any float, infinities and NaN included.
 * @param range Magnitude spanned either side of zero: finite, above zero (asserted).
 * @param width Bits, 2 to 32 (asserted).
 * @return The code, ready for BitWriter::writeBits at @p width.
 */
uint32_t toSigned(float value, float range, uint32_t width);

/// Read back what toSigned wrote at @p width (2 to 32, asserted), bounded to the same @p range: finite, above zero (asserted).
float fromSigned(uint32_t raw, float range, uint32_t width);

/**
 * @brief The code for @p value on a grid of @p step from @p low, @p width bits wide.
 *
 * Rounded to the nearest step; below @p low is the first code and past the last the width holds is the last. NaN is the first code.
 *
 * @param value Any float, infinities and NaN included.
 * @param low   The value the first code stands for: finite (asserted).
 * @param step  How far apart two codes are: finite, above zero (asserted).
 * @param width Bits, 1 to 32 (asserted).
 * @return The code, ready for BitWriter::writeBits at @p width.
 */
uint32_t toFixed(float value, float low, float step, uint32_t width);

/// The value toFixed's code @p raw stands for on the grid of @p step from @p low, each finite and the step above zero (asserted): unbounded, as a damaged packet can carry any code.
float fromFixed(uint32_t raw, float low, float step);

/**
 * @brief Bits a fixed-point field needs to cover @p span at @p step.
 *
 * @param span  The width of the range, from its lowest value to its highest: finite, zero or more, and at most 2^32 - 1 steps once rounded, as a field is at most 32 bits (asserted).
 * @param step  How far apart two codes are: finite, above zero (asserted).
 * @return The fewest bits whose codes reach across @p span.
 */
uint32_t fixedBits(float span, float step);

/**
 * @brief Write a rotation as its three smallest components, each @p componentBits wide.
 *
 * Two bits say which is the largest; q and -q write the same bits.
 *
 * @param out           The packet.
 * @param value         The rotation; normalized before it is written, and written as identity when it cannot be: a NaN or an infinity in it, or a squared length a float overflows or rounds to zero.
 * @param componentBits Bits each of the three takes, 2 to 32 (asserted).
 */
void writeRotation(BitWriter& out, const glm::quat& value, uint32_t componentBits);

/// Read back what writeRotation wrote at @p componentBits (2 to 32, asserted), normalized.
glm::quat readRotation(BitReader& in, uint32_t componentBits);

} // namespace Vkm::Network
