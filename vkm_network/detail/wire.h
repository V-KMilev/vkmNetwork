#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vkm_network/link.h"
#include "vkm_network/udp_socket.h"
#include "vkm_network/detail/connection.h"

namespace Vkm::Network {

/// What a datagram is; Hello, Challenge and Refuse, their numbers and their layouts, read alike at every version of the wire, so two builds always refuse each other readably.
enum class Kind : uint8_t {
    Hello     = 1,  ///< Guest to host: let me join, speaking this protocol, saying these bytes.
    Challenge = 2,  ///< Host to guest: say Hello again with this token, to show you hear me.
    Refuse    = 3,  ///< Host to guest: no, and why.
    Welcome   = 4,  ///< Host to guest: you are admitted, and what the host says to it.
    Data      = 5,  ///< Either way: a payload, and the messages riding it.
    Goodbye   = 6,  ///< Either way: I am going.
};

constexpr uint16_t WIRE_TAG     = 0x6E76;  ///< "vn", the first two bytes of every datagram: one that opens otherwise is no endpoint's.
constexpr uint8_t  WIRE_VERSION = 1;       ///< This version of the wire. A Hello at another is refused as another protocol; a Welcome, Data or Goodbye at another is dropped unread.

constexpr size_t PREFIX_BYTES             = 12;                                       ///< What every datagram opens with: the tag, the version, the kind and a token.
constexpr size_t HELLO_BYTES              = PREFIX_BYTES + 4;                         ///< A Hello's before its own bytes: the protocol.
constexpr size_t CHALLENGE_BYTES          = PREFIX_BYTES + 8;                         ///< A Challenge's whole: the token of the Hello it answers.
constexpr size_t REFUSE_BYTES             = PREFIX_BYTES + 1;                         ///< A Refuse's before the host's bytes: the refusal.
constexpr size_t MESSAGES_ACKNOWLEDGED_AT = PREFIX_BYTES + Connection::HEADER_BYTES;  ///< Where a Welcome, Data or Goodbye says the newest message taken, after the connection's header.
constexpr size_t CONNECTED_BYTES          = MESSAGES_ACKNOWLEDGED_AT + 2;             ///< A Welcome's, Data's or Goodbye's before its messages: the connection's header and the newest message taken.

static_assert(
    CONNECTED_BYTES + 1 + MAX_PAYLOAD == UdpSocket::MAX_DATAGRAM,
    "a payload leaves a byte for the messages' flags"
);

/// What every datagram opens with, read.
struct Prefix {
    uint8_t  version = 0;
    uint8_t  kind    = 0;  ///< A Kind at this version; another version may send kinds this one has no name for.
    uint64_t token   = 0;
};

/**
 * @brief Read the prefix of @p datagram.
 *
 * @param datagram As the socket took it.
 * @param prefix   Filled when it answers true.
 * @return False for a datagram too short to hold a prefix, or opening with no WIRE_TAG.
 */
bool readPrefix(const std::vector<uint8_t>& datagram, Prefix& prefix);

/// Empty @p out, then write the prefix of a datagram of @p kind carrying @p token, at this version.
void writePrefix(std::vector<uint8_t>& out, Kind kind, uint64_t token);

/// Whether @p size bytes fit what a datagram carries for an application, MAX_PAYLOAD; past it they are refused, said unless @p said, which it sets.
bool fitsPayload(size_t size, bool& said);

/// Whether @p seconds is a time a clock here moves on by: finite, and zero or more.
bool isTime(float seconds);

} // namespace Vkm::Network
