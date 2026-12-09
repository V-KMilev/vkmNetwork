#define VKM_LOG_CATEGORY "NET"

#include "vkm_network/quantize.h"

#include <algorithm>
#include <cfloat>

#include "vkm_log/assert.h"

#include "vkm_network/bit_stream.h"

// Each float operation must round once, as SSE does. x87 rounds later, and its codes would not match those of other machines.
static_assert(FLT_EVAL_METHOD == 0, "the coders round each float operation once");

namespace Vkm::Network {

// No float function of glm or the standard library is called here (docs/how-it-works.md, "The same bits on every machine").
namespace {

constexpr float ROTATION_RANGE = 0.707106781186547524400844362104849039f;  ///< 1/sqrt(2), the most that any component but the largest has in a unit quaternion.

int32_t signedLevels(uint32_t width) {
    VKM_ASSERT(width >= 2 && width <= 32, "a signed field is 2 to 32 bits, not %u", width);
    // One fewer than half of the codes on each side of zero, so that the middle code is exactly zero.
    return static_cast<int32_t>((1u << (width - 1u)) - 1u);
}

bool isFinite(float value) {
    return __builtin_isfinite(value);
}

bool isAboveZero(float value) {
    return isFinite(value) && value > 0.0f;
}

bool isGrid(float low, float step) {
    return isFinite(low) && isAboveZero(step);
}

glm::quat quaternion(float w, float x, float y, float z) {
    // By name, because glm's defines change the order its constructors take them in.
    glm::quat q;
    q.w = w;
    q.x = x;
    q.y = y;
    q.z = z;
    return q;
}

float lengthSquared(const glm::quat& q) {
    // The order of adding decides the codes, so it must not change.
    return (q.w * q.w + q.x * q.x) + (q.y * q.y + q.z * q.z);
}

glm::quat normalized(const glm::quat& q) {
    const float length = __builtin_sqrtf(lengthSquared(q));
    if (length <= 0.0f) return quaternion(1.0f, 0.0f, 0.0f, 0.0f);
    // Multiplying by the inverse, and not dividing, decides the codes too.
    const float inverse = 1.0f / length;
    return quaternion(q.w * inverse, q.x * inverse, q.y * inverse, q.z * inverse);
}

} // namespace

uint32_t toSigned(float value, float range, uint32_t width) {
    const int32_t levels = signedLevels(width);
    if (!VKM_GUARD(isAboveZero(range), "a signed range is finite and above zero, not %f", range)) {
        return static_cast<uint32_t>(levels);
    }
    if (__builtin_isnan(value)) return static_cast<uint32_t>(levels);
    const float ratio   = value / range;
    const float clamped = ratio < -1.0f ? -1.0f : (ratio > 1.0f ? 1.0f : ratio);
    // A float rounds the levels up past 25 bits. Unclamped, the lowest value would wrap to the top code and read back as the highest.
    const int64_t rounded = __builtin_llroundf(clamped * static_cast<float>(levels));
    const int64_t step    = std::clamp<int64_t>(rounded, -levels, levels);
    return static_cast<uint32_t>(step + levels);
}

float fromSigned(uint32_t raw, float range, uint32_t width) {
    const int32_t levels = signedLevels(width);
    if (!VKM_GUARD(isAboveZero(range), "a signed range is finite and above zero, not %f", range)) {
        return 0.0f;
    }
    // Only a damaged packet holds the top code. 64 bits, because at 32-bit codes the difference does not fit in 32.
    const int64_t step = std::min<int64_t>(static_cast<int64_t>(raw) - levels, levels);
    return (static_cast<float>(step) / static_cast<float>(levels)) * range;
}

uint32_t toFixed(float value, float low, float step, uint32_t width) {
    VKM_ASSERT(width >= 1 && width <= 32, "a fixed-point field is 1 to 32 bits, not %u", width);
    if (!VKM_GUARD(isGrid(low, step), "a grid is finite and steps above zero, not %f by %f", low, step)) {
        return 0;
    }
    const float  offset = (value - low) / step;
    const double top    = static_cast<double>((1ull << width) - 1ull);
    if (!(offset > 0.0f)) return 0;  // NaN too.
    if (static_cast<double>(offset) >= top) return static_cast<uint32_t>(top);
    // Not + 0.5f: past 2^23 a float cannot hold a half, and the sum would round to even.
    return static_cast<uint32_t>(__builtin_llroundf(offset));
}

float fromFixed(uint32_t raw, float low, float step) {
    if (!VKM_GUARD(isGrid(low, step), "a grid is finite and steps above zero, not %f by %f", low, step)) {
        return 0.0f;
    }
    return low + static_cast<float>(raw) * step;
}

uint32_t fixedBits(float span, float step) {
    // The top of the span gets code span / step, rounded to the nearest as toFixed() does. In double, adding the half is exact.
    const bool   grid = isFinite(span) && span >= 0.0f && isAboveZero(step);
    const double need = grid ? static_cast<double>(span / step) + 0.5 : 0.0;
    if (!VKM_GUARD(
        grid && need < 4294967296.0,
        "a span is finite and zero or more, its step finite and above zero, and the span at most 2^32 - 1 steps, not %f by %f",
        span,
        step
    )) {
        return 0;
    }
    uint32_t bits = 1;
    double range = 2.0;
    while (range <= need) {
        range *= 2.0;
        ++bits;
    }
    return bits;
}

void writeRotation(BitWriter& out, const glm::quat& value, uint32_t componentBits) {
    glm::quat q = normalized(value);
    // Without a length of 1, it would be written as a half turn.
    if (!(lengthSquared(q) > 0.5f)) q = quaternion(1.0f, 0.0f, 0.0f, 0.0f);
    const float parts[4] = { q.x, q.y, q.z, q.w };

    uint32_t largest = 0;
    for (uint32_t i = 1; i < 4; ++i) {
        if (__builtin_fabsf(parts[i]) > __builtin_fabsf(parts[largest])) largest = i;
    }

    const float flip = parts[largest] < 0.0f ? -1.0f : 1.0f;

    out.writeBits(largest, 2);
    for (uint32_t i = 0; i < 4; ++i) {
        if (i == largest) continue;
        out.writeBits(toSigned(parts[i] * flip, ROTATION_RANGE, componentBits), componentBits);
    }
}

glm::quat readRotation(BitReader& in, uint32_t componentBits) {
    const uint32_t largest = in.readBits(2);

    float parts[4];
    float sum = 0.0f;
    for (uint32_t i = 0; i < 4; ++i) {
        if (i == largest) continue;
        parts[i] = fromSigned(in.readBits(componentBits), ROTATION_RANGE, componentBits);
        sum += parts[i] * parts[i];
    }

    // The length is 1.
    parts[largest] = __builtin_sqrtf(sum < 1.0f ? 1.0f - sum : 0.0f);

    return normalized(quaternion(parts[3], parts[0], parts[1], parts[2]));
}

} // namespace Vkm::Network
