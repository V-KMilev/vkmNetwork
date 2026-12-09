#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "vkm_network/address.h"
#include "vkm_network/link.h"

namespace Vkm::Network {

/**
 * @brief The end that joins a Host.
 *
 * It says Hello until the host answers, and then keeps one connection to it.
 *
 * Each frame, call update(), then poll() until it returns false, and then send. See docs/how-it-works.md, "The endpoints".
 */
class Guest {
    public:
        /**
         * @brief What poll() hands on.
         *
         * Keep one across calls, so that its buffers are reused.
         */
        struct Event {
            enum class Kind : uint8_t {
                Welcome,  ///< The host admitted this end.
                Refused,  ///< The host refused this end, which is now closed.
                Payload,  ///< The host's payload. An empty one is a keep-alive.
                Message,  ///< The host's message. Each arrives once, in order, and after the payload of the datagram that brought it. Otherwise messages and payloads have no order between them.
                Leave,    ///< The host is gone, and this end is now closed.
            };

            Kind                  kind    = Kind::Welcome;
            Refusal               refusal = Refusal::Host;    ///< For a Refused.
            Ending                ending  = Ending::Goodbye;  ///< For a Leave.
            std::vector<uint8_t>  bytes;                      ///< What the host said in a Welcome or a Refused, a payload or a message.
            std::vector<uint16_t> acknowledged;               ///< For a Payload: the sequences of this end's packets that it confirms, each reported once. Empty payloads that this end sent by itself are among them.
        };

        static constexpr float HELLO_SECONDS = 0.1f;  ///< How often an unanswered Hello is repeated, and at most how often a Challenge is answered at once.

    public:
        Guest();

        /// Say goodbye to the host.
        ~Guest();

        Guest(const Guest& other) = delete;
        Guest& operator=(const Guest& other) = delete;

        Guest(Guest && other) = delete;
        Guest& operator=(Guest && other) = delete;

    public:
        /**
         * @brief Ask @p host to let this end join, and say Hello at once.
         *
         * A connection this end already has is left first. Without a Welcome within TIMEOUT_SECONDS, poll() hands on a Leave with Ending::Silence.
         *
         * @param host     Where the host is.
         * @param protocol A number for what the application speaks, which must be the host's number too.
         * @param hello    The application's bytes, by which the host decides. May be null only when @p size is zero (asserted).
         * @param size     At most MAX_PAYLOAD.
         * @param backlog  How many datagrams may wait between two update()s, at least one (asserted). See Host::open().
         * @return False when @p host is the null address, when the hello is longer than MAX_PAYLOAD, which is logged, or when no socket would open, which the socket logs.
         */
        [[nodiscard]] bool connect(
            const Address& host,
            uint32_t protocol,
            const uint8_t* hello,
            size_t size,
            size_t backlog = GUEST_BACKLOG
        );

        /**
         * @brief Say goodbye and close.
         *
         * Safe when closed.
         */
        void leave();

        /**
         * @brief Move this end's clocks on, and let poll() read as many datagrams as the backlog.
         *
         * Call it once a frame, before poll().
         *
         * @param seconds Wall-clock time, finite and at least zero (asserted). At most KEEPALIVE_SECONDS of it counts as the host's silence.
         */
        void update(float seconds);

        /**
         * @brief Hand on the next event, reading as many datagrams as that takes.
         *
         * A host silent past TIMEOUT_SECONDS is given up on once the socket is read empty. Before this returns false, an unanswered Hello is repeated, and once welcomed, an end that sent nothing for KEEPALIVE_SECONDS sends an empty payload.
         *
         * @param event Filled completely. A field that its kind does not use, and every field when this returns false, has the value of a new Event.
         * @return False when there is nothing more this update.
         */
        bool poll(Event& event);

        /**
         * @brief Refuse the payload that the last poll() handed on, so that the host learns it was not taken.
         *
         * Call it before the next send(), poll(), leave() or connect() (asserted).
         */
        void refusePayload();

        /**
         * @brief The sequence number that the next send() will have, by which an acknowledgement names it.
         *
         * Read it after this frame's polls, because a poll may send a keep-alive, which uses a number. A refused send() uses none.
         *
         * @return Zero before the Welcome and once closed, because send() refuses then. No acknowledgement names zero.
         */
        uint16_t nextSequence() const;

        /**
         * @brief Send @p payload to the host, with as many waiting messages as fit beside it.
         *
         * @param payload The application's bytes. May be null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD.
         * @return False when nothing was sent: before the Welcome, once closed, for a payload longer than MAX_PAYLOAD, logged once per connect, or when the socket fails, which the socket logs.
         */
        bool send(const uint8_t* payload, size_t size);

        /**
         * @brief Keep a message for the host until it has arrived.
         *
         * Each arrives once, in order.
         *
         * One kept before the Welcome goes out after it.
         *
         * @param bytes The message.
         * @param size  1 to MAX_MESSAGE_BYTES.
         * @return False, and nothing is kept, when this end is closed, when the message is empty or too long, or when 32767 messages already wait, the most whose numbers the wire tells apart.
         */
        [[nodiscard]] bool say(const uint8_t* bytes, size_t size);

        /// How the connection to the host is doing.
        Link link() const;

        /// The port this end uses, or zero while closed.
        uint16_t localPort() const;

        /// True from connect() until this end leaves, is refused or loses the host.
        bool isOpen() const;

    private:
        struct State;

    private:
        std::unique_ptr<State> m_state;
};

} // namespace Vkm::Network
