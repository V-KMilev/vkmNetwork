#pragma once

#include <cstddef>
#include <cstdint>

#include "vkm_network/udp_socket.h"

namespace Vkm::Network {

constexpr size_t MAX_PAYLOAD = UdpSocket::MAX_DATAGRAM - 23;  ///< The most bytes that a payload, a hello, a welcome or a refusal carries. At least 23 bytes frame a payload (docs/how-it-works.md, "The datagram").

constexpr size_t MAX_MESSAGE_BYTES = 255;  ///< The length takes one byte on the wire.

constexpr float PEER_SENDS_PER_SECOND   = 64.0f;  ///< The datagrams a second that the default backlogs assume each peer sends.
constexpr float SECONDS_BETWEEN_UPDATES = 0.25f;  ///< How long the default backlogs assume a caller may go between two update()s.

/**
 * @brief The datagrams that @p peers send between two update()s at those rates.
 *
 * A caller whose peers send more, or that may go longer between updates, passes its own backlog.
 */
constexpr size_t backlogFor(size_t peers) {
    return static_cast<size_t>(static_cast<float>(peers) * PEER_SENDS_PER_SECOND * SECONDS_BETWEEN_UPDATES);
}

constexpr size_t HOST_BACKLOG  = backlogFor(32);  ///< Host::open()'s default, for 32 peers.
constexpr size_t GUEST_BACKLOG = backlogFor(1);   ///< Guest::connect()'s default, as a guest hears only its host.

constexpr float TIMEOUT_SECONDS = 5.0f;  ///< How long the other end may be silent before it is given up on. Host::setTimeout() can allow a peer more.

constexpr float KEEPALIVE_SECONDS = TIMEOUT_SECONDS / 5.0f;  ///< How long an end sends nothing before it sends an empty payload. One update() adds at most this to the other end's silence, so that a long frame counts as one missed payload.

/// How well a connection is doing, as one end measures it.
struct Link {
    float    roundTrip          = 0.0f;  ///< Smoothed, in seconds. Zero until a trip longer than zero has been timed.
    float    roundTripVariation = 0.0f;  ///< How much the round trip varies, in seconds, smoothed.
    uint64_t packetsTaken       = 0;     ///< The other end's packets taken since the connection began.
    uint64_t packetsMissed      = 0;     ///< The other end's packets never taken since the first one taken, a refused one counted. The loss over a span is its share of the two counts' growth in that span.
};

/**
 * @brief Why a host refused a join, or a packet of a guest that it does not have.
 *
 * Every version of the wire reads these numbers alike.
 */
enum class Refusal : uint8_t {
    Protocol = 1,  ///< The guest speaks another protocol or another version of the wire. On a join, a refusal number that this version does not know also reads as this.
    Host     = 2,  ///< The host's application refused, and the refusal's bytes say why.
    Gone     = 3,  ///< The host has no such guest any more. A guest hears it as Ending::Gone.
};

/// How a connection ended, told to the end that did not end it.
enum class Ending : uint8_t {
    Goodbye,
    Silence,  ///< No packet was taken for longer than the time-out.
    Gone,     ///< Told to a guest alone: the host does not know it any more. The guest was silent for longer than its time-out, or the host was opened anew, or its Goodbye was lost.
};

} // namespace Vkm::Network
