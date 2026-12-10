// The coders: a float as a signed or fixed-point code, and a rotation as its smallest three.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/quaternion.hpp>

#include "vkm_log/assert.h"

#include "vkm_network/bit_stream.h"
#include "vkm_network/quantize.h"

#include "vkm_test/check.h"
#include "vkm_test/scratch.h"

namespace {

using namespace Vkm::Network;

const float ROTATION_RANGE = glm::one_over_root_two<float>();  ///< A component other than the largest, either side of zero.

uint32_t middleCode(uint32_t width) { return (1u << (width - 1u)) - 1u; }

uint32_t rawOf(float value) {
    uint32_t raw = 0;
    std::memcpy(&raw, &value, sizeof(raw));
    return raw;
}

// NaN once either is, where std::max keeps the first.
template <typename T>
T worse(T worst, T error) { return std::isnan(error) || error > worst ? error : worst; }

// Radians, worked out in double.
double angleBetween(const glm::quat& a, const glm::quat& b) {
    const glm::dquat delta = glm::conjugate(glm::dquat(a)) * glm::dquat(b);
    return 2.0 * std::atan2(glm::length(glm::dvec3(delta.x, delta.y, delta.z)), std::abs(delta.w));
}

std::vector<uint8_t> rotationBytes(const glm::quat& q, uint32_t width) {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 16);
    writeRotation(out, q, width);
    return bytes;
}

glm::quat roundTrip(const glm::quat& q, uint32_t width) {
    const std::vector<uint8_t> bytes = rotationBytes(q, width);
    BitReader in(bytes.data(), bytes.size());
    return readRotation(in, width);
}

const glm::quat TILTED(0.8f, 0.6f, 0.0f, 0.0f);

const std::vector<uint8_t> WRITTEN_AT_START_UP = rotationBytes(TILTED, 11);  ///< Coded before main(), as a consumer's own start-up code may, which can run ahead of the library's.
const glm::quat READ_AT_START_UP = roundTrip(TILTED, 11);

} // namespace

TEST("a signed code is zero exactly at its middle at every width, the range's ends at the end codes, and NaN is zero") {
    const float range = 3.0f;
    for (uint32_t width = 2; width <= 32; ++width) {
        const uint32_t middle = middleCode(width);
        CHECK(toSigned(0.0f, range, width) == middle);
        CHECK(toSigned(-0.0f, range, width) == middle);
        CHECK(fromSigned(middle, range, width) == 0.0f);
        CHECK(toSigned(std::numeric_limits<float>::quiet_NaN(), range, width) == middle);

        CHECK(toSigned(range, range, width) == 2u * middle);
        CHECK(toSigned(-range, range, width) == 0u);
        CHECK(fromSigned(2u * middle, range, width) == range);
        CHECK(fromSigned(0u, range, width) == -range);

        // Past the range, clamped to its ends.
        CHECK(toSigned(range * 4.0f, range, width) == 2u * middle);
        CHECK(toSigned(-range * 4.0f, range, width) == 0u);
        CHECK(toSigned(std::numeric_limits<float>::infinity(), range, width) == 2u * middle);
        CHECK(toSigned(-std::numeric_limits<float>::infinity(), range, width) == 0u);
    }
}

TEST("a signed code reads back within half a step, and a corrupt one inside the range") {
    const float range = 2.0f;
    for (uint32_t width = 2; width <= 16; ++width) {
        const float step = range / static_cast<float>(middleCode(width));
        float worst = 0.0f;
        for (int i = -100; i <= 100; ++i) {
            const float value = range * static_cast<float>(i) / 100.0f;
            const float back  = fromSigned(toSigned(value, range, width), range, width);
            worst = worse(worst, std::abs(back - value));
        }
        CHECK(worst <= step * 0.5f + 1e-6f);

        // The top code, which only a damaged packet carries.
        const uint32_t top = (1u << width) - 1u;
        CHECK(fromSigned(top, range, width) <= range);
        CHECK(fromSigned(top, range, width) >= -range);
    }
    CHECK(fromSigned(0xFFFFFFFFu, range, 32) <= range);
    CHECK(fromSigned(0xFFFFFFFFu, range, 32) >= -range);
}

TEST("a fixed-point code rounds to the nearest step, is clamped at both ends, and NaN is the first code") {
    const float low  = -4.0f;
    const float step = 0.25f;
    CHECK(toFixed(low, low, step, 8) == 0u);
    CHECK(toFixed(low + 2.4f * step, low, step, 8) == 2u);
    CHECK(toFixed(low + 2.6f * step, low, step, 8) == 3u);
    CHECK(toFixed(low - 10.0f, low, step, 8) == 0u);
    // Under the first code by less than a step, which would round to one code under it.
    CHECK(toFixed(low - 0.7f * step, low, step, 8) == 0u);
    CHECK(toFixed(-std::numeric_limits<float>::infinity(), low, step, 8) == 0u);
    CHECK(toFixed(low + 1000.0f, low, step, 8) == 255u);
    CHECK(toFixed(std::numeric_limits<float>::infinity(), low, step, 8) == 255u);
    CHECK(toFixed(1e30f, low, step, 32) == 0xFFFFFFFFu);
    CHECK(toFixed(std::numeric_limits<float>::quiet_NaN(), low, step, 8) == 0u);
    CHECK(toFixed(std::numeric_limits<float>::quiet_NaN(), low, step, 32) == 0u);
    CHECK(toFixed(0.49999997f, 0.0f, 1.0f, 8) == 0u);
    CHECK(fromFixed(0u, low, step) == low);
    CHECK(fromFixed(3u, low, step) == low + 0.75f);
    CHECK(fromFixed(255u, low, step) == low + 63.75f);
}

TEST("fixedBits is the fewest bits whose codes reach across the span, a span between two steps, a zero span and the widest a field reaches too") {
    for (const float step : {1.0f, 0.25f, 0.001f}) {
        for (const float span : {1.0f, 2.0f, 2.5f, 3.0f, 3.6f, 4.0f, 5.0f, 7.9f, 100.0f, 1024.0f}) {
            const uint32_t bits = fixedBits(span, step);
            const float    top  = fromFixed(toFixed(span, 0.0f, step, bits), 0.0f, step);
            CHECK_NEAR(top, span, step * 0.5f);
            // One fewer does not reach.
            if (bits > 1) {
                CHECK(fromFixed(toFixed(span, 0.0f, step, bits - 1), 0.0f, step) < span - step * 0.5f);
            }
        }
    }
    // The widest: 2^32 - 256 steps, the float under 2^32, so a top code of 32 bits.
    CHECK(fixedBits(4294967040.0f, 1.0f) == 32u);
    CHECK(fixedBits(2147483520.0f, 0.5f) == 32u);
    CHECK(fixedBits(0.0f, 1.0f) == 1u);
    // A span whose top is half a step past a code is coded as the code after it.
    CHECK(fixedBits(1.5f, 1.0f) == 2u);
    // Where a float adding the half would round up to the next power of two.
    CHECK(fixedBits(16777215.0f, 1.0f) == 24u);
}

TEST("fixedBits answers alike under its caller's -ffast-math, for spans whose quotient -ffast-math rounds to the other side of a power of two") {
    // Each span read at run time and each step a constant, as a consumer sizes a field from its settings; compiled in the caller under -ffast-math, these took a bit more or fewer.
    volatile float spans[] = {25.55f, 409.55f, 2.25f, 38.25f, 5.115f, 327.675f};
    CHECK(fixedBits(spans[0], 0.1f) == 8u);
    CHECK(fixedBits(spans[1], 0.1f) == 12u);
    CHECK(fixedBits(spans[2], 0.3f) == 3u);
    CHECK(fixedBits(spans[3], 0.3f) == 7u);
    CHECK(fixedBits(spans[4], 0.01f) == 10u);
    CHECK(fixedBits(spans[5], 0.01f) == 16u);
}

TEST("a rotation comes back within the angle its width allows, the identity exactly, one that cannot be normalized as the identity, and q and -q alike") {
    for (const uint32_t width : {8u, 11u, 16u}) {
        // Each of the three is off by at most half a step, sqrt(3) halves together; the largest, made from them and never under a half, at most doubles that on the sphere, and a rotation turns twice its quaternion's angle: 2 sqrt(3) steps.
        const double allowed = 2.0 * std::sqrt(3.0) * ROTATION_RANGE / middleCode(width) * 1.01 + 1e-6;
        double worst = 0.0;
        for (int i = 0; i < 4000; ++i) {
            const float     t = static_cast<float>(i);
            const glm::quat q = glm::normalize(glm::quat(
                std::sin(t * 1.3f), std::cos(t * 0.7f), std::sin(t * 2.9f + 1.0f), std::cos(t * 0.31f + 2.0f)
            ));
            worst = worse(worst, angleBetween(q, roundTrip(q, width)));
        }
        CHECK(worst <= allowed);
    }

    const glm::quat identity(1.0f, 0.0f, 0.0f, 0.0f);
    CHECK(roundTrip(identity, 11) == identity);
    // One that cannot be normalized is identity too, as a NaN signed code is zero; writeRotation's doc says which those are.
    const float nan      = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const glm::quat broken[] = {
        glm::quat(nan, 0.0f, 0.0f, 0.0f),
        glm::quat(1.0f, nan, 0.0f, 0.0f),
        glm::quat(infinity, 0.0f, 0.0f, 0.0f),
        glm::quat(0.5f, 0.5f, -infinity, 0.5f),
        glm::quat(1e20f, 1e20f, 0.0f, 0.0f),
        glm::quat(0.0f, 0.0f, 0.0f, 0.0f),
        glm::quat(1e-23f, 1e-23f, 0.0f, 0.0f),
        glm::quat(1e-23f, 1e-23f, 1e-23f, 1e-23f),
    };
    for (const glm::quat& rotation : broken) CHECK(roundTrip(rotation, 11) == identity);

    const glm::quat q = glm::normalize(glm::quat(-0.3f, 0.5f, -0.7f, 0.2f));
    std::vector<uint8_t> plus;
    std::vector<uint8_t> minus;
    BitWriter            a(plus, 16);
    BitWriter            b(minus, 16);
    writeRotation(a, q, 11);
    writeRotation(b, -q, 11);
    CHECK(plus == minus);
}

TEST("a rotation coded by start-up code, before main, is coded as any other") {
    CHECK(WRITTEN_AT_START_UP == rotationBytes(TILTED, 11));
    CHECK(READ_AT_START_UP == roundTrip(TILTED, 11));
}

TEST("a rotation read from any code is a unit quaternion") {
    float worst = 0.0f;
    for (uint32_t seed = 0; seed < 3000; ++seed) {
        // Patterns of bits spread over the codes, the impossible ones included: three components at their ends.
        const uint32_t word = seed * 2654435761u;
        const uint8_t raw[] = {
            static_cast<uint8_t>(word), static_cast<uint8_t>(word >> 8), static_cast<uint8_t>(word >> 16),
            static_cast<uint8_t>(word >> 24), static_cast<uint8_t>(seed), 0xFF,
        };
        BitReader in(raw, sizeof(raw));
        const glm::quat q = readRotation(in, 11);
        worst = worse(worst, std::abs(glm::length(q) - 1.0f));
    }
    CHECK(worst <= 1e-5f);

    const uint8_t extremes[] = {0xFC, 0xFF, 0xFF, 0xFF, 0xFF};
    BitReader     in(extremes, sizeof(extremes));
    CHECK_NEAR(glm::length(readRotation(in, 11)), 1.0f, 1e-5f);
}

TEST("fixed values and rotations at fixed widths encode to fixed bytes") {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 64);
    // A stick's axes, 8 bits across +/-1.
    for (const float axis : {-1.0f, -0.5f, 0.0f, 0.25f, 1.0f}) out.writeBits(toSigned(axis, 1.0f, 8), 8);
    // Positions, 20 bits from -512 at a millimeter.
    const uint32_t positionBits = fixedBits(1024.0f, 0.001f);
    CHECK(positionBits == 20u);
    for (const float position : {-512.0f, 0.0f, 1.25f, 256.0f}) {
        out.writeBits(toFixed(position, -512.0f, 0.001f, positionBits), positionBits);
    }
    // Velocities, 16 bits across +/-200.
    for (const float velocity : {-200.0f, 0.0f, 3.5f, 200.0f}) {
        out.writeBits(toSigned(velocity, 200.0f, 16), 16);
    }
    // Rotations, 11 bits a component.
    writeRotation(out, glm::quat(1.0f, 0.0f, 0.0f, 0.0f), 11);
    writeRotation(out, glm::quat(0.5f, 0.5f, 0.5f, 0.5f), 11);
    writeRotation(out, glm::quat(0.8f, 0.6f, 0.0f, 0.0f), 11);
    writeRotation(out, glm::quat(-0.8f, 0.6f, 0.0f, 0.0f), 11);

    // The codes: axes 0 63 127 159 254; positions 0 512000 513250 768000; velocities 0 32767 33340 65534; rotations (largest, then the other three) 3 1023 1023 1023, 0 1746 1746 1746, 3 1891 1023 1023, 3 155 1023 1023.
    const std::vector<uint8_t> expected = {
        0x00, 0x3F, 0x7F, 0x9F, 0xFE, 0x00, 0x00, 0x00, 0x00, 0x7D, 0xE2, 0xD4,
        0x07, 0x80, 0xBB, 0x00, 0x00, 0xFF, 0x7F, 0x3C, 0x82, 0xFE, 0xFF, 0xFF,
        0xEF, 0x7F, 0xFF, 0x43, 0xDA, 0xD2, 0x96, 0xF6, 0x63, 0xFF, 0xDF, 0xFF,
        0xDE, 0xC4, 0xFF, 0xFE, 0x07,
    };
    CHECK(bytes == expected);
}

TEST("the coders give the same results on every machine, where a fused multiply-add would give others") {
    // Results a build that fuses (-mfma, x86-64-v3) would change in the library, were it not for -ffp-contract=off; each case says which compilers fuse it. Bits are compared, so the test's own arithmetic, which a consumer's flags may fuse, decides nothing.

    // A position on a millimeter grid from -512: the code times the step, then the low end added, each rounded; both compilers fuse it.
    CHECK(rawOf(fromFixed(2597u, -512.0f, 0.001f)) == 0xC3FEB396u);

    // A rotation read: the largest from the sum of the others' squares, then normalized; both fuse it.
    const uint8_t coded[] = {0xD5, 0x02, 0xE3, 0x6B, 0x65};
    BitReader in(coded, sizeof(coded));
    const glm::quat back = readRotation(in, 11);
    CHECK(rawOf(back.w) == 0x3E80D1B9u);
    CHECK(rawOf(back.x) == 0xBF14FDD1u);
    CHECK(rawOf(back.y) == 0x3F0BA385u);
    CHECK(rawOf(back.z) == 0x3F0C5229u);
}

TEST("coders.cpp's own checks tell NaN from a number under a consumer's -ffast-math too") {
    // Read at run time, as worse() reads a coder's answer. Under -ffinite-math-only, which -ffast-math holds, worse() would pass a rotation read back as NaN.
    volatile float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(std::isnan(worse(0.0, static_cast<double>(nan))));
}

TEST("a rotation's codes and what is read back stay as recorded, where another order of operations would give others") {
    // Each result changes if the squared length is summed in another order, or the components divided by the length instead of multiplied by its inverse.
    const glm::quat turned(-0x1.42bbccp-1f, 0x1.434f78p-1f, -0x1.37249cp-1f, 0x1.e998d8p-1f);
    CHECK(rotationBytes(turned, 16) == (std::vector<uint8_t>{0x06, 0x3D, 0xE3, 0xCE, 0x84, 0xC3, 0x00}));

    const uint8_t coded[] = {0x71, 0xA8, 0x1F, 0xAA, 0xAB};
    BitReader in(coded, sizeof(coded));
    const glm::quat back = readRotation(in, 11);
    CHECK(rawOf(back.w) == 0xBD70A6BFu);
    CHECK(rawOf(back.x) == 0xBEAAEEE8u);
    CHECK(rawOf(back.y) == 0x3F4698E8u);
    CHECK(rawOf(back.z) == 0xBF08404Au);
}

TEST("a fixed-point code is the nearest step past 2^23 steps too, where a float holds no half") {
    int wrong = 0;
    for (uint32_t code = (1u << 23) + 1u; code < (1u << 23) + 64u; ++code) {
        if (toFixed(static_cast<float>(code), 0.0f, 1.0f, 24) != code) ++wrong;
    }
    CHECK(wrong == 0);
}

TEST("with the library's asserts on, a broken precondition stops the program") {
    if (!Vkm::Log::ASSERTS) Vkm::Test::skip("the library's asserts are off in this build");
    // A signed field is 2 to 32 bits, a fixed-point one 1 to 32.
    CHECK(Vkm::Test::inChild([] { toSigned(1.0f, 1.0f, 1); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { toSigned(1.0f, 1.0f, 33); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { toFixed(1.0f, 0.0f, 1.0f, 0); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { toFixed(1.0f, 0.0f, 1.0f, 33); }) == Vkm::Test::Ended::Stopped);

    // A range or a step not finite or not above zero, a low end not finite, and a span not finite or below zero, coding, decoding or sizing.
    const float infinity = std::numeric_limits<float>::infinity();
    const float nan      = std::numeric_limits<float>::quiet_NaN();
    for (const float bad : {0.0f, -1.0f, infinity, -infinity, nan}) {
        CHECK(Vkm::Test::inChild([bad] { toSigned(1.0f, bad, 8); }) == Vkm::Test::Ended::Stopped);
        CHECK(Vkm::Test::inChild([bad] { fromSigned(1u, bad, 8); }) == Vkm::Test::Ended::Stopped);
        CHECK(Vkm::Test::inChild([bad] { toFixed(1.0f, 0.0f, bad, 8); }) == Vkm::Test::Ended::Stopped);
        CHECK(Vkm::Test::inChild([bad] { fromFixed(1u, 0.0f, bad); }) == Vkm::Test::Ended::Stopped);
        CHECK(Vkm::Test::inChild([bad] { fixedBits(1.0f, bad); }) == Vkm::Test::Ended::Stopped);
    }
    for (const float bad : {infinity, -infinity, nan}) {
        CHECK(Vkm::Test::inChild([bad] { toFixed(1.0f, bad, 1.0f, 8); }) == Vkm::Test::Ended::Stopped);
        CHECK(Vkm::Test::inChild([bad] { fromFixed(1u, bad, 1.0f); }) == Vkm::Test::Ended::Stopped);
    }
    for (const float bad : {-1.0f, infinity, -infinity, nan}) {
        CHECK(Vkm::Test::inChild([bad] { fixedBits(bad, 1.0f); }) == Vkm::Test::Ended::Stopped);
    }
    // Nor a span past the 2^32 codes of a field: 2^32 steps, and steps a float's quotient overflows.
    CHECK(Vkm::Test::inChild([] { fixedBits(4294967296.0f, 1.0f); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { fixedBits(1e30f, 1e-30f); }) == Vkm::Test::Ended::Stopped);
    // The largest float is a range, a low end, a step and a span as any other, a span may be zero, and one as wide as a field reaches is one.
    const float most = std::numeric_limits<float>::max();
    CHECK(Vkm::Test::inChild([most] {
        toSigned(1.0f, most, 8);
        fromSigned(1u, most, 8);
        toFixed(1.0f, -most, most, 8);
        fromFixed(1u, -most, most);
        fixedBits(most, most);
        fixedBits(0.0f, most);
        fixedBits(4294967040.0f, 1.0f);
    }) == Vkm::Test::Ended::Returned);
}

TEST("with the library's asserts off, a range, a low end, a step or a span out of its range is refused: an encoder answers the code NaN gets, a decoder and fixedBits zero, and each says why at Error") {
    if (Vkm::Log::ASSERTS) Vkm::Test::skip("the library's asserts are on in this build");
    const float nan      = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const uint32_t width   = 8;
    const uint32_t nanCode = toSigned(nan, 1.0f, width);
    for (const float bad : {0.0f, -1.0f, infinity, -infinity, nan}) {
        for (const float value : {-1.0f, 0.0f, 1.0f, infinity, nan}) {
            CHECK(toSigned(value, bad, width) == nanCode);
            CHECK(toFixed(value, 0.0f, bad, width) == 0u);
        }
        CHECK(fromSigned(1u, bad, width) == 0.0f);
        CHECK(fromFixed(1u, 0.0f, bad) == 0.0f);
        CHECK(fixedBits(1.0f, bad) == 0u);
    }
    for (const float bad : {infinity, -infinity, nan}) {
        CHECK(toFixed(1.0f, bad, 1.0f, width) == 0u);
        CHECK(fromFixed(1u, bad, 1.0f) == 0.0f);
    }
    for (const float bad : {-1.0f, infinity, -infinity, nan}) CHECK(fixedBits(bad, 1.0f) == 0u);
    CHECK(fixedBits(4294967296.0f, 1.0f) == 0u);
    CHECK(fixedBits(1e30f, 1e-30f) == 0u);
    CHECK(fixedBits(4294967040.0f, 1.0f) == 32u);
    // Once a call: five ranges and five steps, each coding five values and decoding one, and sizing with the step; three low ends coding one and decoding one; four spans, and two past a field, sizing.
    CHECK(Vkm::Test::countInLog("a signed range is finite and above zero") == 30);
    CHECK(Vkm::Test::countInLog("a grid is finite and steps above zero") == 36);
    CHECK(Vkm::Test::countInLog("a span is finite and zero or more") == 11);
    CHECK(Vkm::Test::countInLog("[ERROR] VKM ASSERT Failed!") == 77);
}
