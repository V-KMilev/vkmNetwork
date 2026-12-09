// The coders of vkm_network/quantize.h.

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

const float ROTATION_RANGE = glm::one_over_root_two<float>();  ///< The most any component but the largest can be, on either side of zero.

uint32_t middleCode(uint32_t width) { return (1u << (width - 1u)) - 1u; }

uint32_t rawOf(float value) {
    uint32_t raw = 0;
    std::memcpy(&raw, &value, sizeof(raw));
    return raw;
}

// NaN once either value is, where std::max would keep the first one.
template <typename T>
T worse(T worst, T error) { return std::isnan(error) || error > worst ? error : worst; }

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

const std::vector<uint8_t> WRITTEN_AT_START_UP = rotationBytes(TILTED, 11);  ///< Coded before main(), possibly before the library's start-up code has run.
const glm::quat READ_AT_START_UP = roundTrip(TILTED, 11);

} // namespace

TEST("a signed code keeps zero and the ends of its range exact at every width") {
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

        // Only a damaged packet carries the top code.
        const uint32_t top = (1u << width) - 1u;
        CHECK(fromSigned(top, range, width) <= range);
        CHECK(fromSigned(top, range, width) >= -range);
    }
    CHECK(fromSigned(0xFFFFFFFFu, range, 32) <= range);
    CHECK(fromSigned(0xFFFFFFFFu, range, 32) >= -range);
}

TEST("a fixed-point code is the nearest step, kept between the first code and the last") {
    const float low  = -4.0f;
    const float step = 0.25f;
    CHECK(toFixed(low, low, step, 8) == 0u);
    CHECK(toFixed(low + 2.4f * step, low, step, 8) == 2u);
    CHECK(toFixed(low + 2.6f * step, low, step, 8) == 3u);
    CHECK(toFixed(low - 10.0f, low, step, 8) == 0u);
    // Below the first code by less than a step. Rounding alone would give one code below zero.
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

TEST("fixedBits() gives the fewest bits that reach across the span") {
    for (const float step : {1.0f, 0.25f, 0.001f}) {
        for (const float span : {1.0f, 2.0f, 2.5f, 3.0f, 3.6f, 4.0f, 5.0f, 7.9f, 100.0f, 1024.0f}) {
            const uint32_t bits = fixedBits(span, step);
            const float    top  = fromFixed(toFixed(span, 0.0f, step, bits), 0.0f, step);
            CHECK_NEAR(top, span, step * 0.5f);
            // One bit fewer does not reach the end of the span.
            if (bits > 1) {
                CHECK(fromFixed(toFixed(span, 0.0f, step, bits - 1), 0.0f, step) < span - step * 0.5f);
            }
        }
    }
    // The largest float below 2^32.
    CHECK(fixedBits(4294967040.0f, 1.0f) == 32u);
    CHECK(fixedBits(2147483520.0f, 0.5f) == 32u);
    CHECK(fixedBits(0.0f, 1.0f) == 1u);
    // Half a step past a code is coded as the next one.
    CHECK(fixedBits(1.5f, 1.0f) == 2u);
    // Adding the half in float would round this span up to the next power of two.
    CHECK(fixedBits(16777215.0f, 1.0f) == 24u);
}

TEST("fixedBits() gives the same answer when its caller is compiled with -ffast-math") {
    // Read at run time, as from a consumer's settings. Compiled in the caller under -ffast-math, these spans took one bit too many or too few.
    volatile float spans[] = {25.55f, 409.55f, 2.25f, 38.25f, 5.115f, 327.675f};
    CHECK(fixedBits(spans[0], 0.1f) == 8u);
    CHECK(fixedBits(spans[1], 0.1f) == 12u);
    CHECK(fixedBits(spans[2], 0.3f) == 3u);
    CHECK(fixedBits(spans[3], 0.3f) == 7u);
    CHECK(fixedBits(spans[4], 0.01f) == 10u);
    CHECK(fixedBits(spans[5], 0.01f) == 16u);
}

TEST("a rotation reads back within the angle that its width allows, and a broken one as the identity") {
    for (const uint32_t width : {8u, 11u, 16u}) {
        // 2 sqrt(3) steps. Three components are each off by at most half a step, so sqrt(3) halves together. The largest is at least a half, which at most doubles that, and a rotation turns by twice its quaternion's angle.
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

TEST("a rotation coded before main() gets the same code as any other") {
    CHECK(WRITTEN_AT_START_UP == rotationBytes(TILTED, 11));
    CHECK(READ_AT_START_UP == roundTrip(TILTED, 11));
}

TEST("a rotation read from any code is a unit quaternion") {
    float worst = 0.0f;
    for (uint32_t seed = 0; seed < 3000; ++seed) {
        // Spread over all the codes, also impossible ones with three components at their ends.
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

TEST("fixed values and rotations encode to fixed bytes") {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 64);
    // 8 bits across +/-1.
    for (const float axis : {-1.0f, -0.5f, 0.0f, 0.25f, 1.0f}) out.writeBits(toSigned(axis, 1.0f, 8), 8);
    // Steps of a thousandth from -512.
    const uint32_t positionBits = fixedBits(1024.0f, 0.001f);
    CHECK(positionBits == 20u);
    for (const float position : {-512.0f, 0.0f, 1.25f, 256.0f}) {
        out.writeBits(toFixed(position, -512.0f, 0.001f, positionBits), positionBits);
    }
    // 16 bits across +/-200.
    for (const float velocity : {-200.0f, 0.0f, 3.5f, 200.0f}) {
        out.writeBits(toSigned(velocity, 200.0f, 16), 16);
    }
    // 11 bits for each component.
    writeRotation(out, glm::quat(1.0f, 0.0f, 0.0f, 0.0f), 11);
    writeRotation(out, glm::quat(0.5f, 0.5f, 0.5f, 0.5f), 11);
    writeRotation(out, glm::quat(0.8f, 0.6f, 0.0f, 0.0f), 11);
    writeRotation(out, glm::quat(-0.8f, 0.6f, 0.0f, 0.0f), 11);

    // Signed, 8 bits: 0 63 127 159 254. Fixed: 0 512000 513250 768000. Signed, 16 bits: 0 32767 33340 65534. Rotations, the largest and then the other three: 3 1023 1023 1023, 0 1746 1746 1746, 3 1891 1023 1023, 3 155 1023 1023.
    const std::vector<uint8_t> expected = {
        0x00, 0x3F, 0x7F, 0x9F, 0xFE, 0x00, 0x00, 0x00, 0x00, 0x7D, 0xE2, 0xD4,
        0x07, 0x80, 0xBB, 0x00, 0x00, 0xFF, 0x7F, 0x3C, 0x82, 0xFE, 0xFF, 0xFF,
        0xEF, 0x7F, 0xFF, 0x43, 0xDA, 0xD2, 0x96, 0xF6, 0x63, 0xFF, 0xDF, 0xFF,
        0xDE, 0xC4, 0xFF, 0xFE, 0x07,
    };
    CHECK(bytes == expected);
}

TEST("the coders give the recorded bits, which a fused multiply-add would change") {
    // With -mfma and without -ffp-contract=off, both compilers would fuse these. Bits are compared, because a consumer's flags may fuse the test's own arithmetic.

    CHECK(rawOf(fromFixed(2597u, -512.0f, 0.001f)) == 0xC3FEB396u);

    const uint8_t coded[] = {0xD5, 0x02, 0xE3, 0x6B, 0x65};
    BitReader in(coded, sizeof(coded));
    const glm::quat back = readRotation(in, 11);
    CHECK(rawOf(back.w) == 0x3E80D1B9u);
    CHECK(rawOf(back.x) == 0xBF14FDD1u);
    CHECK(rawOf(back.y) == 0x3F0BA385u);
    CHECK(rawOf(back.z) == 0x3F0C5229u);
}

TEST("the coder tests can tell NaN from a number even under -ffast-math") {
    // Read at run time. Under -ffinite-math-only, worse() would accept a rotation that reads back as NaN.
    volatile float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(std::isnan(worse(0.0, static_cast<double>(nan))));
}

TEST("a rotation gives the recorded bits, which another order of operations would change") {
    // Summing the squared length in another order, or dividing by the length, would change each result.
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

TEST("a fixed-point code is still the nearest step past 2^23 steps") {
    int wrong = 0;
    for (uint32_t code = (1u << 23) + 1u; code < (1u << 23) + 64u; ++code) {
        if (toFixed(static_cast<float>(code), 0.0f, 1.0f, 24) != code) ++wrong;
    }
    CHECK(wrong == 0);
}

TEST("with asserts on, a width, a range or a step that breaks a coder's rules stops the program") {
    if (!Vkm::Log::ASSERTS) Vkm::Test::skip("the library's asserts are off in this build");
    CHECK(Vkm::Test::inChild([] { toSigned(1.0f, 1.0f, 1); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { toSigned(1.0f, 1.0f, 33); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { toFixed(1.0f, 0.0f, 1.0f, 0); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { toFixed(1.0f, 0.0f, 1.0f, 33); }) == Vkm::Test::Ended::Stopped);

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
    // 2^32 steps, and a division that overflows a float.
    CHECK(Vkm::Test::inChild([] { fixedBits(4294967296.0f, 1.0f); }) == Vkm::Test::Ended::Stopped);
    CHECK(Vkm::Test::inChild([] { fixedBits(1e30f, 1e-30f); }) == Vkm::Test::Ended::Stopped);
    // The largest float is valid, and so is a span of zero.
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

TEST("with asserts off, a coder refuses a range or a step that breaks its rules and logs why") {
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
    // Ranges: 5 bad ones in 6 calls each. Grids: 5 bad steps in 6 calls each, 3 bad low ends in 2 each. Spans: the 5 bad steps, 4 bad spans and 2 too wide.
    CHECK(Vkm::Test::countInLog("a signed range is finite and above zero") == 30);
    CHECK(Vkm::Test::countInLog("a grid is finite and steps above zero") == 36);
    CHECK(Vkm::Test::countInLog("a span is finite and zero or more") == 11);
    CHECK(Vkm::Test::countInLog("[ERROR] VKM ASSERT Failed!") == 77);
}
