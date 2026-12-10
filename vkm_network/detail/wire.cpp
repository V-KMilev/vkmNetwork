#define VKM_LOG_CATEGORY "NET"

#include "vkm_network/detail/wire.h"

#include <utility>

#include "vkm_log/logger.h"

#include "vkm_network/detail/little_endian.h"

namespace Vkm::Network {

bool readPrefix(const std::vector<uint8_t>& datagram, Prefix& prefix) {
    if (datagram.size() < PREFIX_BYTES || readLittleEndian<uint16_t>(&datagram[0]) != WIRE_TAG) return false;
    prefix.version = datagram[2];
    prefix.kind    = datagram[3];
    prefix.token   = readLittleEndian<uint64_t>(&datagram[4]);
    return true;
}

void writePrefix(std::vector<uint8_t>& out, Kind kind, uint64_t token) {
    out.resize(PREFIX_BYTES);
    writeLittleEndian(&out[0], WIRE_TAG);
    out[2] = WIRE_VERSION;
    out[3] = static_cast<uint8_t>(kind);
    writeLittleEndian(&out[4], token);
}

bool fitsPayload(size_t size, bool& said) {
    if (size <= MAX_PAYLOAD) return true;
    if (!std::exchange(said, true)) {
        LOG_ERROR(
            "Refusing %zu bytes to send: a datagram carries at most %zu; "
            "further oversized sends are not repeated",
            size,
            MAX_PAYLOAD
        );
    }
    return false;
}

bool isTime(float seconds) {
    // Not the standard library's or glm's: a build that does not inline one may link a consumer's copy, compiled under its flags.
    return __builtin_isfinite(seconds) && seconds >= 0.0f;
}

} // namespace Vkm::Network
