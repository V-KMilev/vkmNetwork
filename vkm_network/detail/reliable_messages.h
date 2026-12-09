#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "vkm_network/link.h"
#include "vkm_network/detail/sequence.h"

namespace Vkm::Network {

class BitReader;
class BitWriter;

/// The messages that one datagram carried, kept until each is handed on.
class Heard {
    public:
        Heard() = default;
        ~Heard() = default;

        Heard(const Heard& other) = default;
        Heard& operator=(const Heard& other) = default;

        Heard(Heard && other) = default;
        Heard& operator=(Heard && other) = default;

    public:
        /// Keep the @p size bytes at @p bytes as the next message.
        void add(const uint8_t* bytes, size_t size);

        /// Forget every message, handed on or not.
        void clear() {
            m_bytes.clear();
            m_ends.clear();
            m_next = 0;
        }

        bool waiting() const { return m_next < m_ends.size(); }

        /// Fill @p out with the next message, and move on.
        void handOn(std::vector<uint8_t>& out);

    private:
        std::vector<uint8_t> m_bytes;     ///< All messages, one after another.
        std::vector<size_t>  m_ends;      ///< Where each message ends in m_bytes.
        size_t               m_next = 0;  ///< The message to hand on next.
};

/**
 * @brief The sending side of messages that must arrive once each, in the order sent.
 *
 * See docs/how-it-works.md, "Messages: once, in order".
 */
class Outbox {
    public:
        static constexpr size_t MOST_WAITING = MOST_AHEAD;  ///< Past it, an acknowledgement of the newest message would read as older than the oldest one waiting.

        static constexpr uint32_t NONE_BITS = 1;  ///< What write() uses when no message fits: the bit that says whether any follow.

        static constexpr uint32_t COUNT_BITS = 7;  ///< For the number of messages in one packet.

        static constexpr size_t MAX_PER_PACKET = (1u << COUNT_BITS) - 1;  ///< The rest wait for the next packet.

    public:
        Outbox() = default;
        ~Outbox() = default;

        Outbox(const Outbox& other) = default;
        Outbox& operator=(const Outbox& other) = default;

        Outbox(Outbox && other) = default;
        Outbox& operator=(Outbox && other) = default;

    public:
        /**
         * @brief Keep @p size bytes to send.
         *
         * @param bytes The message.
         * @param size  1 to MAX_MESSAGE_BYTES.
         * @return False, and nothing is kept, when the message is null, empty or too long, or when MOST_WAITING messages are waiting.
         */
        bool push(const uint8_t* bytes, size_t size);

        /**
         * @brief Write the oldest waiting messages that fit in @p budgetBits.
         *
         * @param out        The packet to write to.
         * @param budgetBits The room left in the packet. NONE_BITS are written even without it.
         * @return How many messages were written.
         */
        size_t write(BitWriter& out, size_t budgetBits) const;

        /**
         * @brief Stop sending every message up to @p newest, because the other end has them.
         *
         * @param newest The latest sequence the other end has, or zero when it has none.
         */
        void acknowledge(uint16_t newest);

        /// How many messages wait to be acknowledged.
        size_t pending() const { return m_pending.size(); }

    private:
        struct Message {
            uint16_t             sequence = 0;
            std::vector<uint8_t> bytes;
        };

    private:
        std::deque<Message> m_pending;
        uint16_t            m_next = 1;  ///< The sequence of the next message. Never zero, which an acknowledgement uses for "none yet".
};

/// The receiving side, which hands on each message once, in the order it was sent.
class Inbox {
    public:
        Inbox() = default;
        ~Inbox() = default;

        Inbox(const Inbox& other) = default;
        Inbox& operator=(const Inbox& other) = default;

        Inbox(Inbox && other) = default;
        Inbox& operator=(Inbox && other) = default;

    public:
        /**
         * @brief Read a packet's messages, and hand on each one that is next in order.
         *
         * A copy is skipped. A message after a gap is dropped, and the sender sends it again. So is one past the Outbox::MAX_PER_PACKET handed on between two acknowledgements, which an Outbox never sends.
         *
         * @param in    The packet, positioned at its messages.
         * @param heard Gets each new message, in order.
         * @return False when the messages did not decode. The ones before the fault were handed on.
         */
        bool read(BitReader& in, Heard& heard);

        /**
         * @brief The acknowledgement to send.
         *
         * It lets Outbox::MAX_PER_PACKET more messages be handed on before the next one.
         *
         * @return The latest sequence handed on, or zero before any.
         */
        uint16_t acknowledge() {
            m_room = Outbox::MAX_PER_PACKET;
            return m_newest;
        }

    private:
        uint16_t m_newest = 0;
        size_t   m_room   = Outbox::MAX_PER_PACKET;  ///< How many messages may be handed on before the next acknowledgement.
};

} // namespace Vkm::Network
