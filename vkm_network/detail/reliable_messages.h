#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "vkm_network/link.h"

namespace Vkm::Network {

class BitReader;
class BitWriter;

/// The messages one datagram carried, until each is handed on.
class Heard {
    public:
        Heard() = default;
        ~Heard() = default;

        Heard(const Heard& other) = default;
        Heard& operator=(const Heard& other) = default;

        Heard(Heard && other) = default;
        Heard& operator=(Heard && other) = default;

    public:
        /// Keep @p size bytes at @p bytes as the next message.
        void add(const uint8_t* bytes, size_t size);

        /// Forget every message, handed on or not.
        void clear() {
            m_bytes.clear();
            m_ends.clear();
            m_next = 0;
        }

        bool waiting() const { return m_next < m_ends.size(); }

        /// Fill @p out with the next message's bytes, and move on.
        void handOn(std::vector<uint8_t>& out);

    private:
        std::vector<uint8_t> m_bytes;     ///< Each message's bytes, one after another.
        std::vector<size_t>  m_ends;      ///< Where each ends in m_bytes.
        size_t               m_next = 0;  ///< The next to hand on.
};

/**
 * @brief The sending half of messages that must arrive: once each, in the order sent.
 *
 * See docs/how-it-works.md, "Messages: once, in order".
 */
class Outbox {
    public:
        static constexpr uint32_t NONE_BITS = 1;  ///< What write() writes when no message fits: the bit saying none follow.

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
         * @param size  Its length, 1 to MAX_MESSAGE_BYTES.
         * @return False, keeping nothing, when it is null, empty or too long, or MESSAGE_WINDOW are waiting.
         */
        bool push(const uint8_t* bytes, size_t size);

        /**
         * @brief Write the oldest messages kept that fit in @p budgetBits.
         *
         * Always at least the one bit saying whether any follow.
         *
         * @param out        The packet.
         * @param budgetBits Room left in it.
         * @return How many were written.
         */
        size_t write(BitWriter& out, size_t budgetBits) const;

        /**
         * @brief The other end has every message up to @p newest: stop sending them.
         *
         * @param newest The latest sequence it has, as its acknowledgement says; zero when it has none.
         */
        void acknowledge(uint16_t newest);

        /// Messages waiting to be acknowledged.
        size_t pending() const { return m_pending.size(); }

    private:
        struct Message {
            uint16_t             sequence = 0;
            std::vector<uint8_t> bytes;
        };

    private:
        std::deque<Message> m_pending;
        uint16_t            m_next = 1;  ///< The next message's sequence, never zero: an acknowledgement of zero has none yet.
};

/// The receiving half: each message handed on once, in the order it was sent.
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
         * @brief Read a packet's messages, handing on each that is the next in order.
         *
         * A copy is skipped; one past a gap, or past MESSAGE_WINDOW since the last acknowledgement, is left for the sender to say again.
         *
         * @param in    The packet, at its messages.
         * @param heard Each new message appended, in order.
         * @return False when the messages did not decode; those before the fault were handed on.
         */
        bool read(BitReader& in, Heard& heard);

        /**
         * @brief The acknowledgement this end sends: the latest sequence handed on.
         *
         * It opens the window again: MESSAGE_WINDOW more messages may be handed on before the next.
         *
         * @return The latest sequence handed on; zero before any.
         */
        uint16_t acknowledge() {
            m_room = MESSAGE_WINDOW;
            return m_newest;
        }

    private:
        uint16_t m_newest = 0;
        size_t   m_room   = MESSAGE_WINDOW;  ///< Still to hand on before the next acknowledgement.
};

} // namespace Vkm::Network
