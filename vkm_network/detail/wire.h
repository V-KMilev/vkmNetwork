#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vkm_network/link.h"
#include "vkm_network/udp_socket.h"
#include "vkm_network/detail/connection.h"

namespace Vkm::Network {

/**
 * @brief What kind of datagram this is.
 *
 * Every version of the wire reads a Hello, a Challenge and a Refuse alike, so two builds can always refuse each other with a reason.
 */
enum class Kind : uint8_t {
    Hello     = 1,  ///< Guest to host: asks to join, with its protocol and its bytes.
    Challenge = 2,  ///< Host to guest: asks for another Hello with this token, which proves that the guest hears the host.
    Refuse    = 3,  ///< Host to guest: refuses the join, and says why.
    Welcome   = 4,  ///< Host to guest: admits the guest, with the host's bytes for it.
    Data      = 5,  ///< Both ways: a payload, and the messages beside it.
    Goodbye   = 6,  ///< Both ways: the sender is leaving.
};

constexpr uint16_t WIRE_TAG     = 0x6E76;  ///< "vn", the first two bytes of every datagram from an endpoint.
constexpr uint8_t  WIRE_VERSION = 1;       ///< A Hello of another version is refused as another protocol. A Welcome, a Data or a Goodbye of one is dropped.

constexpr size_t PREFIX_BYTES             = 12;                                       ///< The tag, the version, the kind and a token, which start every datagram.
constexpr size_t HELLO_BYTES              = PREFIX_BYTES + 4;                         ///< A Hello up to its own bytes: the prefix and the protocol.
constexpr size_t CHALLENGE_BYTES          = PREFIX_BYTES + 8;                         ///< A whole Challenge: the prefix and the token of the Hello it answers.
constexpr size_t REFUSE_BYTES             = PREFIX_BYTES + 1;                         ///< A Refuse up to the host's bytes: the prefix and the refusal.
constexpr size_t MESSAGES_ACKNOWLEDGED_AT = PREFIX_BYTES + Connection::HEADER_BYTES;  ///< Where a Welcome, a Data or a Goodbye has the newest message its sender has taken.
constexpr size_t CONNECTED_BYTES          = MESSAGES_ACKNOWLEDGED_AT + 2;             ///< A Welcome, a Data or a Goodbye up to its messages.

static_assert(
    CONNECTED_BYTES + 1 + MAX_PAYLOAD == UdpSocket::MAX_DATAGRAM,
    "a payload leaves a byte for the messages' flags"
);

/// The start of every datagram, once it is read.
struct Prefix {
    uint8_t  version = 0;
    uint8_t  kind    = 0;  ///< A Kind, or one that another version sends and this one has no name for.
    uint64_t token   = 0;
};

/**
 * @brief Read the prefix of @p datagram.
 *
 * @param datagram The datagram as the socket gave it.
 * @param prefix   Filled when this returns true.
 * @return False when the datagram is too short for a prefix, or does not start with WIRE_TAG.
 */
bool readPrefix(const std::vector<uint8_t>& datagram, Prefix& prefix);

/// Make @p out the prefix of a datagram of @p kind with @p token and this version.
void writePrefix(std::vector<uint8_t>& out, Kind kind, uint64_t token);

/**
 * @brief Whether @p size is at most MAX_PAYLOAD.
 *
 * When it is not and @p said is false, logs it and sets @p said.
 */
bool fitsPayload(size_t size, bool& said);

/// Whether @p seconds can move a clock on: finite and at least zero.
bool isTime(float seconds);

} // namespace Vkm::Network
