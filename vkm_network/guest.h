#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "vkm_network/address.h"
#include "vkm_network/link.h"

namespace Vkm::Network {

/**
 * @brief The end that joins a Host: it says Hello until the host answers, then keeps one connection to it.
 *
 * Once a frame: update(), then poll() until it answers false, then the sends. A Challenge is taken only when it echoes the token this end holds, and a Refuse or anything after only when it carries it, so a forger who never saw this end's Hello can neither seat nor refuse it. See docs/how-it-works.md, "The endpoints".
 */
class Guest {
    public:
        /// What poll() hands on; a caller keeps one across calls, so its buffers are reused.
        struct Event {
            enum class Kind : uint8_t {
                Welcome,  ///< The host admitted this end, saying bytes.
                Refused,  ///< The host would not, for refusal, and why in bytes when its application said; this end is closed.
                Payload,  ///< The host's payload, empty for a keep-alive, and which packets of this end's it acknowledges.
                Message,  ///< The host's message: each once, in the order it said them, after the payload of the datagram that brought it; messages are not ordered with payloads.
                Leave,    ///< The host is gone, as ending says; this end is closed.
            };

            Kind                  kind    = Kind::Welcome;
            Refusal               refusal = Refusal::Host;    ///< A Refused's.
            Ending                ending  = Ending::Goodbye;  ///< A Leave's.
            std::vector<uint8_t>  bytes;                      ///< A Welcome's or a Refused's bytes, a payload or a message.
            std::vector<uint16_t> acknowledged;               ///< A Payload's: which of this end's packets it confirms, each once, by sequence: what nextSequence() named, and the keep-alives this end sent of its own.
        };

        static constexpr float HELLO_SECONDS = 0.1f;  ///< How often an unanswered Hello is said again: what a lost one costs. It is said again at once to a Challenge, to one in this time at most.

    public:
        Guest();

        /// Says goodbye.
        ~Guest();

        Guest(const Guest& other) = delete;
        Guest& operator=(const Guest& other) = delete;

        Guest(Guest && other) = delete;
        Guest& operator=(Guest && other) = delete;

    public:
        /**
         * @brief Ask @p host to let this end join, leaving first what it had joined, and say Hello at once.
         *
         * With no Welcome after TIMEOUT_SECONDS of silence since the connect, which no Challenge ends, poll() hands on a Leave by Ending::Silence.
         *
         * @param host     Where the host is.
         * @param protocol What the application speaks, which the host's must be.
         * @param hello    The application's bytes for the host to vet; null only when @p size is zero (asserted).
         * @param size     At most MAX_PAYLOAD.
         * @return False when @p host is the null address, the hello is past MAX_PAYLOAD (said once a connect), or no socket would open, which the socket says.
         */
        [[nodiscard]] bool connect(const Address& host, uint32_t protocol, const uint8_t* hello, size_t size);

        /// Say goodbye, and close; safe when closed.
        void leave();

        /// Move this end's clocks on by @p seconds of wall clock, finite and at least zero (asserted), of which at most MAX_SILENCE_PER_UPDATE count as the host's silence, and let poll() read MAX_READS_PER_UPDATE more datagrams: once a frame, before poll().
        void update(float seconds);

        /**
         * @brief Hand on the next event, reading datagrams as it needs.
         *
         * Once the socket is empty, or this update's reads are spent, the host is given up on when silent past TIMEOUT_SECONDS, an unanswered Hello is said again every HELLO_SECONDS, and a keep-alive goes once this end, welcomed, has sent nothing for KEEPALIVE_SECONDS.
         *
         * @param event Filled whole: what its kind does not use, and all of it when this returns false, reads as a new Event's.
         * @return False when nothing more comes this update.
         */
        bool poll(Event& event);

        /**
         * @brief Refuse the payload the last poll() handed on, so the host hears it was not taken: its packet is no longer acknowledged.
         *
         * Only before sending, polling, leaving or connecting again: a send carries the acknowledgement out, a poll may take the next payload or send a keep-alive, and leaving closes what took it (asserted).
         */
        void refusePayload();

        /**
         * @brief The sequence the next send() goes out as, which an acknowledgement names: for a sender that must remember what that packet claimed.
         *
         * Zero until the Welcome and once closed, as send() refuses then: no acknowledgement names zero. A send refused for its size goes out as nothing, and its number goes to the next packet. Read after this frame's polls: a poll may send a keep-alive, which takes the number.
         */
        uint16_t nextSequence() const;

        /**
         * @brief Send the host @p payload, with the messages kept that fit in the room it leaves.
         *
         * @param payload The application's bytes; null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD.
         * @return False until the Welcome, as no seat holds it yet, once closed, past MAX_PAYLOAD (said once a connect), or when the socket would not send it, which it says.
         */
        bool send(const uint8_t* payload, size_t size);

        /**
         * @brief Keep a message for the host: it rides every packet sent, as many as fit, until the host says it has it, and arrives once, in order; one kept before the Welcome rides the first packets after it.
         *
         * @param bytes The message.
         * @param size  1 to MAX_MESSAGE_BYTES.
         * @return False, keeping nothing, when closed, when it is empty or too long, or MESSAGE_WINDOW are waiting.
         */
        [[nodiscard]] bool say(const uint8_t* bytes, size_t size);

        /// How the connection to the host is doing.
        Link link() const;

        /// The port this end took; zero while closed.
        uint16_t localPort() const;

        /// From connect() until this end leaves, is refused, or loses the host.
        bool isOpen() const;

    private:
        struct State;

    private:
        std::unique_ptr<State> m_state;
};

} // namespace Vkm::Network
