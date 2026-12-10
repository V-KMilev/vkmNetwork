#define VKM_LOG_CATEGORY "NET"

#include "vkm_network/quantize.h"

#include <algorithm>
#include <cfloat>

#include "vkm_log/assert.h"

#include "vkm_network/bit_stream.h"

// The recorded codes need each float operation rounded once, as SSE does: x87 keeps them wider, and rounds otherwise.
static_assert(FLT_EVAL_METHOD == 0, "the coders round each float operation once");

namespace Vkm::Network {

// Not the standard library's or glm's: a build that does not inline one may link a consumer's copy, compiled under its flags.
namespace {

constexpr float ROTATION_RANGE = 0.707106781186547524400844362104849039f;  ///< 1/sqrt(2): no component but the largest of a unit quaternion passes it.

// One fewer than half the codes either side of zero, so a middle code is exactly zero.
int32_t signedLevels(uint32_t width) {
    VKM_ASSERT(width >= 2 && width <= 32, "a signed field is 2 to 32 bits, not %u", width);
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

// Set by name: glm's constructors take the components in an order its defines change.
glm::quat quaternion(float w, float x, float y, float z) {
    glm::quat q;
    q.w = w;
    q.x = x;
    q.y = y;
    q.z = z;
    return q;
}

// Summed in this order, as the codes were recorded.
float lengthSquared(const glm::quat& q) {
    return (q.w * q.w + q.x * q.x) + (q.y * q.y + q.z * q.z);
}

// Multiplied by the inverse length, as the codes were recorded: identity where the length is not above zero.
glm::quat normalized(const glm::quat& q) {
    const float length = __builtin_sqrtf(lengthSquared(q));
    if (length <= 0.0f) return quaternion(1.0f, 0.0f, 0.0f, 0.0f);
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
    // Held to the levels: past 25 bits a float rounds them up, and the low end, one code under zero, would wrap to the top code and read back as the high end.
    const int64_t rounded = __builtin_llroundf(clamped * static_cast<float>(levels));
    const int64_t step    = std::clamp<int64_t>(rounded, -levels, levels);
    return static_cast<uint32_t>(step + levels);
}

float fromSigned(uint32_t raw, float range, uint32_t width) {
    const int32_t levels = signedLevels(width);
    if (!VKM_GUARD(isAboveZero(range), "a signed range is finite and above zero, not %f", range)) {
        return 0.0f;
    }
    // The top code is one toSigned never writes; a damaged packet still can. In 64 bits, as at 32 bits a code less the levels does not fit.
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
    if (!(offset > 0.0f)) return 0;  // NaN too: converted, it is undefined.
    if (static_cast<double>(offset) >= top) return static_cast<uint32_t>(top);
    // llround, not + 0.5f: past 2^23 a float holds no half, and the sum rounds to even.
    return static_cast<uint32_t>(__builtin_llroundf(offset));
}

float fromFixed(uint32_t raw, float low, float step) {
    if (!VKM_GUARD(isGrid(low, step), "a grid is finite and steps above zero, not %f by %f", low, step)) {
        return 0.0f;
    }
    return low + static_cast<float>(raw) * step;
}

uint32_t fixedBits(float span, float step) {
    // The span's top is code span / step rounded to the nearest, as toFixed writes it, which codes 0 to range - 1 reach once range passes it plus a half: in double, where adding the half is exact. A field is at most 32 bits, so 2^32 codes at most.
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
    // Not unit length after normalized, which could not make it one: it would go out as a half turn. Identity, as toSigned makes NaN zero.
    if (!(lengthSquared(q) > 0.5f)) q = quaternion(1.0f, 0.0f, 0.0f, 0.0f);
    const float parts[4] = { q.x, q.y, q.z, q.w };

    uint32_t largest = 0;
    for (uint32_t i = 1; i < 4; ++i) {
        if (__builtin_fabsf(parts[i]) > __builtin_fabsf(parts[largest])) largest = i;
    }

    // q and -q are the same rotation, so the largest's sign need not travel.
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

    // The largest, from the unit length.
    parts[largest] = __builtin_sqrtf(sum < 1.0f ? 1.0f - sum : 0.0f);

    return normalized(quaternion(parts[3], parts[0], parts[1], parts[2]));
}

} // namespace Vkm::Network
