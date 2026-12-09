#pragma once

#include <cstdint>

#include <glm/ext/quaternion_float.hpp>

namespace Vkm::Network {

class BitReader;
class BitWriter;

/**
 * @brief The code for @p value in [-@p range, @p range], @p width bits wide, in which zero is exact.
 *
 * @param value Any float. One outside the range is clamped to it, and NaN becomes zero.
 * @param range The largest magnitude on each side of zero: finite and above zero (asserted).
 * @param width 2 to 32 (asserted).
 * @return The code, for BitWriter::writeBits() at @p width.
 */
uint32_t toSigned(float value, float range, uint32_t width);

/**
 * @brief The value of a code that toSigned() made with the same @p range, finite and above zero, and the same @p width, 2 to 32 (both asserted).
 *
 * Never outside the range.
 */
float fromSigned(uint32_t raw, float range, uint32_t width);

/**
 * @brief The code for @p value on a grid that starts at @p low with steps of @p step, @p width bits wide.
 *
 * @param value Any float, rounded to the nearest step. One below @p low and NaN get the first code, and one past the grid's end the last code that @p width holds.
 * @param low   The value of the first code: finite (asserted).
 * @param step  The distance between two codes: finite and above zero (asserted).
 * @param width 1 to 32 (asserted).
 * @return The code, for BitWriter::writeBits() at @p width.
 */
uint32_t toFixed(float value, float low, float step, uint32_t width);

/**
 * @brief The value of a code that toFixed() made with the same @p low, finite, and the same @p step, finite and above zero (both asserted).
 *
 * It is not held to the range that the sender meant: a damaged packet can hold any code.
 */
float fromFixed(uint32_t raw, float low, float step);

/**
 * @brief How many bits a fixed-point field needs to cover @p span at @p step.
 *
 * @param span  Finite, at least zero and, rounded, at most 2^32 - 1 steps (asserted).
 * @param step  The distance between two codes: finite and above zero (asserted).
 * @return The fewest bits whose codes cover @p span.
 */
uint32_t fixedBits(float span, float step);

/**
 * @brief Write a rotation as its three smallest components, and two bits that name the largest.
 *
 * q and -q are the same rotation and write the same bits.
 *
 * @param out           The packet to write to.
 * @param value         Normalized first. One that cannot be, with a NaN or an infinity, or a squared length that overflows a float or rounds to zero, is written as the identity.
 * @param componentBits How many bits each component has, 2 to 32 (asserted).
 */
void writeRotation(BitWriter& out, const glm::quat& value, uint32_t componentBits);

/// Read the rotation that writeRotation() wrote with the same @p componentBits, 2 to 32 (asserted), and normalize it.
glm::quat readRotation(BitReader& in, uint32_t componentBits);

} // namespace Vkm::Network
