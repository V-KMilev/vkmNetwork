#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vkm_network/address.h"
#include "vkm_network/link.h"
#include "vkm_network/detail/connection.h"
#include "vkm_network/detail/reliable_messages.h"
#include "vkm_network/detail/wire.h"

namespace Vkm::Network {

/**
 * @brief One conversation, at one end: its connection, its messages either way, and the token that proves a datagram the peer's.
 *
 * Made when the conversation starts, whole, so its outbox starts with the peer's inbox. See docs/how-it-works.md, "The endpoints".
 */
class Channel {
    public:
        Channel(const Address& peer, uint64_t token);
        ~Channel() = default;

        Channel(const Channel& other) = delete;
        Channel& operator=(const Channel& other) = delete;

        Channel(Channel && other) = default;
        Channel& operator=(Channel && other) = default;

    public:
        /**
         * @brief Make @p out a datagram of @p kind on this conversation: the header, the messages that fit in the room @p payload leaves, oldest first (none in a Goodbye), then @p payload.
         *
         * @param kind    Welcome, Data or Goodbye.
         * @param payload The application's bytes; null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD (asserted).
         * @param out     Filled; not where @p payload is.
         */
        void frame(Kind kind, const uint8_t* payload, size_t size, std::vector<uint8_t>& out);

        /**
         * @brief Take a Welcome, Data or Goodbye the peer sent, as its token shows.
         *
         * The token is checked first, so a datagram forged from the peer's address moves nothing. The messages are read before the connection judges the datagram, and each new one is handed on even when it is not taken: the inbox takes each once, in order, from whichever datagram carries it.
         *
         * @param datagram     As the socket took it.
         * @param prefix       Its prefix, read.
         * @param acknowledged Filled, for a Data, with the packets of this end's it confirms; cleared first.
         * @param heard        Given each new message it carries, in order.
         * @return Where its payload starts; zero when it is not taken: another token, too short, messages that do not decode (said once), or no newer than one taken.
         */
        size_t take(
            const std::vector<uint8_t>& datagram,
            const Prefix& prefix,
            std::vector<uint16_t>& acknowledged,
            Heard& heard
        );

        /// Keep a message to send, as Outbox::push.
        bool say(const uint8_t* bytes, size_t size) { return m_outbox.push(bytes, size); }

        /// Put back what the last take() moved of the connection, so the peer says that payload again.
        void refuse() { m_connection.refuse(); }

        /// Move the connection's clock on by @p seconds of wall clock, and the time since this end last sent.
        void update(float seconds);

        /// Whether the peer has been silent past this conversation's time-out.
        bool timedOut() const { return m_connection.timedOut(m_timeout); }

        /// Whether this end has sent nothing for KEEPALIVE_SECONDS.
        bool quiet() const { return m_quiet >= KEEPALIVE_SECONDS; }

        /// Allow the peer @p seconds of silence before it times out.
        void setTimeout(float seconds) { m_timeout = seconds; }

        /// Prove datagrams by @p token from now on: a guest's, once a Challenge gives it one.
        void setToken(uint64_t token) { m_token = token; }

        /// Talk to @p peer from now on: a guest's host, where its Challenge came from.
        void setPeer(const Address& peer) { m_peer = peer; }

        uint64_t token() const { return m_token; }

        const Address& peer() const { return m_peer; }

        uint16_t nextSequence() const { return m_connection.nextSequence(); }

        Link link() const;

    private:
        Address    m_peer;
        uint64_t   m_token = 0;
        Connection m_connection;
        Outbox     m_outbox;
        Inbox      m_inbox;

        std::vector<uint8_t> m_messages;  ///< Scratch: the messages a frame carries, as bits.

        double m_quiet       = 0.0;              ///< Seconds since this end last framed a datagram here.
        float  m_timeout     = TIMEOUT_SECONDS;  ///< Silence allowed the peer.
        bool   m_saidGarbled = false;            ///< Whether messages that did not decode were said: once a conversation, as the peer decides how often.
};

} // namespace Vkm::Network
