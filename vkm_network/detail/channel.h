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
 * @brief One end of one conversation: the connection, the messages in both directions, and the token that proves a datagram comes from the peer.
 *
 * See docs/how-it-works.md, "The endpoints".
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
         * @brief Make @p out the next datagram: the header, the oldest messages that fit beside @p payload, then @p payload.
         *
         * @param kind    Welcome, Data or Goodbye. A Goodbye carries no messages.
         * @param payload The application's bytes. May be null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD (asserted).
         * @param out     Filled with the datagram. It must not be the buffer that holds @p payload.
         */
        void frame(Kind kind, const uint8_t* payload, size_t size, std::vector<uint8_t>& out);

        /**
         * @brief Take a Welcome, a Data or a Goodbye, if its token shows that the peer sent it.
         *
         * New messages are handed on even when the datagram is then not taken.
         *
         * @param datagram     The datagram as the socket gave it.
         * @param prefix       Its prefix, already read.
         * @param acknowledged Cleared, then filled for a Data with the sequences of this end's packets that it confirms.
         * @param heard        Gets each new message the datagram carries, in order.
         * @return Where the payload starts, or zero when the datagram is not taken: its token is another one, it is too short, its messages do not decode (logged once), or it is no newer than one already taken.
         */
        size_t take(
            const std::vector<uint8_t>& datagram,
            const Prefix& prefix,
            std::vector<uint16_t>& acknowledged,
            Heard& heard
        );

        /**
         * @brief Keep a message to send.
         *
         * Outbox::push() says which ones it refuses.
         */
        bool say(const uint8_t* bytes, size_t size) { return m_outbox.push(bytes, size); }

        /// Undo what the last take() changed in the connection, so that the peer sends that payload's content again.
        void refuse() { m_connection.refuse(); }

        /// Move the clocks on by @p seconds of wall-clock time.
        void update(float seconds);

        /// Whether the peer has been silent longer than its time-out.
        bool timedOut() const { return m_connection.timedOut(m_timeout); }

        /// Whether this end has sent nothing for KEEPALIVE_SECONDS.
        bool quiet() const { return m_quiet >= KEEPALIVE_SECONDS; }

        /// Let the peer be silent for @p seconds before it times out.
        void setTimeout(float seconds) { m_timeout = seconds; }

        /// Expect @p token on datagrams from now on.
        void setToken(uint64_t token) { m_token = token; }

        /// Talk to @p peer from now on.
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

        std::vector<uint8_t> m_messages;  ///< The messages that frame() packs. A member only to be reused.

        double m_quiet       = 0.0;              ///< Seconds since this end last made a datagram.
        float  m_timeout     = TIMEOUT_SECONDS;  ///< How many seconds the peer may be silent.
        bool   m_saidGarbled = false;            ///< Whether messages that did not decode were logged. Once per conversation, because the peer decides how often it sends them.
};

} // namespace Vkm::Network
