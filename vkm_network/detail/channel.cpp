#define VKM_LOG_CATEGORY "NET"

#include "vkm_network/detail/channel.h"

#include <utility>

#include "vkm_log/assert.h"
#include "vkm_log/logger.h"

#include "vkm_network/bit_stream.h"
#include "vkm_network/udp_socket.h"
#include "vkm_network/detail/little_endian.h"

namespace Vkm::Network {

Channel::Channel(const Address& peer, uint64_t token)
    : m_peer(peer)
    , m_token(token)
{}

void Channel::frame(Kind kind, const uint8_t* payload, size_t size, std::vector<uint8_t>& out) {
    VKM_ASSERT(size <= MAX_PAYLOAD, "a payload is at most %zu bytes, not %zu", MAX_PAYLOAD, size);
    VKM_ASSERT(payload || size == 0, "%zu bytes of payload are somewhere, not at null", size);

    writePrefix(out, kind, m_token);
    out.resize(CONNECTED_BYTES);
    m_connection.writeHeader(&out[PREFIX_BYTES]);
    writeLittleEndian(&out[MESSAGES_ACKNOWLEDGED_AT], m_inbox.acknowledge());

    // A goodbye carries none: what is not yet acknowledged goes with the end that leaves.
    const size_t room = UdpSocket::MAX_DATAGRAM - CONNECTED_BYTES - size;
    BitWriter messages(m_messages, room);
    m_outbox.write(messages, kind == Kind::Goodbye ? 0 : 8u * room);
    out.insert(out.end(), m_messages.begin(), m_messages.end());
    if (size > 0) out.insert(out.end(), payload, payload + size);

    m_quiet = 0.0;
}

size_t Channel::take(
    const std::vector<uint8_t>& datagram,
    const Prefix& prefix,
    std::vector<uint16_t>& acknowledged,
    Heard& heard
) {
    acknowledged.clear();
    // The messages' flag byte at least follows the header.
    if (prefix.token != m_token || datagram.size() <= CONNECTED_BYTES) return 0;

    BitReader messages(&datagram[CONNECTED_BYTES], datagram.size() - CONNECTED_BYTES);
    if (!m_inbox.read(messages, heard)) {
        if (!std::exchange(m_saidGarbled, true)) {
            LOG_WARNING(
                "Messages from %s did not decode, so their datagram was not taken; "
                "further ones are not repeated",
                m_peer.toString().c_str()
            );
        }
        return 0;
    }

    if (!m_connection.accept(&datagram[PREFIX_BYTES], acknowledged)) return 0;
    m_outbox.acknowledge(readLittleEndian<uint16_t>(&datagram[MESSAGES_ACKNOWLEDGED_AT]));
    // Taken, and timed, but handed on with a payload alone.
    if (prefix.kind != static_cast<uint8_t>(Kind::Data)) acknowledged.clear();
    return CONNECTED_BYTES + messages.byteCount();
}

void Channel::update(float seconds) {
    m_connection.advance(seconds);
    m_quiet += seconds;
}

Link Channel::link() const {
    Link link;
    link.roundTrip          = m_connection.roundTrip();
    link.roundTripVariation = m_connection.roundTripVariation();
    link.lossFraction       = m_connection.lossFraction();
    return link;
}

} // namespace Vkm::Network
