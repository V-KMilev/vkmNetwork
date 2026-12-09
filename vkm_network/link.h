#pragma once

#include <cstddef>
#include <cstdint>

#include "vkm_network/udp_socket.h"

namespace Vkm::Network {

constexpr size_t MAX_PAYLOAD = UdpSocket::MAX_DATAGRAM - 23;  ///< The most bytes a payload, a hello, a welcome or a refusal carries: a datagram less the 23 an endpoint frames it with at least (docs/how-it-works.md, "The datagram").

constexpr size_t MAX_MESSAGE_BYTES = 255;  ///< Longest message: its length goes on the wire in a byte.

constexpr size_t MESSAGE_WINDOW = 64;  ///< Most messages a sender holds unacknowledged, and a receiver hands on between two acknowledgements.

constexpr size_t MAX_READS_PER_UPDATE = 512;  ///< The most datagrams an endpoint's poll()s read between two update()s, each dropped unread counted among them. Draining until empty would make a frame's cost the senders' choice; what is left waits. A datagram a frame from each of 512 peers: a host whose peers send more falls behind.

constexpr float TIMEOUT_SECONDS = 5.0f;  ///< Silence after which the other end is given up on: how long a seat outlasts a peer that vanished, and the longest stall a live one outlasts unless Host::setTimeout allows it more.

constexpr float MAX_SILENCE_PER_UPDATE = 0.25f;  ///< The most of one update()'s seconds that count as the other end's silence: a frame spent stalled, as loading, gives no one up by itself. A frame longer than a quarter second is a stall, not play.

static_assert(MAX_SILENCE_PER_UPDATE < TIMEOUT_SECONDS, "one update gives no one up");

constexpr float KEEPALIVE_SECONDS = TIMEOUT_SECONDS / 5.0f;  ///< Seconds of sending nothing at which an end sends an empty payload, so its peer hears that it is there: five to a time-out, so a live end is given up on only once five in a row are lost.

/// How a connection is doing, as one end measures it.
struct Link {
    float roundTrip          = 0.0f;  ///< Seconds, smoothed; zero until a trip longer than zero has been timed.
    float roundTripVariation = 0.0f;  ///< How much the round trip varies, in seconds, smoothed the same way.
    float lossFraction       = 0.0f;  ///< What fraction of the other end's packets were not taken since the connection began, in [0, 1).
};

/// Why a host refused a join, as every version of the wire reads it.
enum class Refusal : uint8_t {
    Protocol = 1,  ///< The guest speaks another protocol, or another version of the wire: the host read nothing more of it. A refusal this version has no name for reads as this, as it came from another version.
    Host     = 2,  ///< The host's application said no, and why in the refusal's bytes.
};

/// How a connection ended, as the end that did not end it hears it.
enum class Ending : uint8_t {
    Goodbye,  ///< The other end said it was going.
    Silence,  ///< No packet of its was taken for longer than its time-out.
};

} // namespace Vkm::Network
