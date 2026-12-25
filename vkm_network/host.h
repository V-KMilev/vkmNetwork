#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "vkm_network/address.h"
#include "vkm_network/link.h"

namespace Vkm::Network {

using PeerId = uint64_t;  ///< Names a peer from admit() until it leaves. A Host never uses an id again.

constexpr PeerId NO_PEER = 0;

/**
 * @brief The end that guests join.
 *
 * It keeps a connection to each guest that the application admits.
 *
 * Each frame, call update(), then poll() until it returns false, and then send. See docs/how-it-works.md, "The endpoints".
 */
class Host {
    public:
        /**
         * @brief What poll() hands on.
         *
         * Keep one across calls, so that its buffers are reused.
         */
        struct Event {
            enum class Kind : uint8_t {
                Join,     ///< A guest has proved its address and asks to join. Answer with admit() or refuse() before the next update(), poll() or close(), or not at all. A guest without an answer asks again every Guest::HELLO_SECONDS, and gives up after TIMEOUT_SECONDS.
                Payload,  ///< A peer's payload. An empty one is a keep-alive.
                Message,  ///< A peer's message. Each arrives once, in order, and after the payload of the datagram that brought it. Otherwise messages and payloads have no order between them.
                Leave,    ///< A peer is gone, and its id names nothing any more.
            };

            Kind                  kind   = Kind::Join;
            PeerId                peer   = NO_PEER;          ///< NO_PEER for a Join.
            Address               from;                      ///< Where a Join came from.
            std::vector<uint8_t>  bytes;                     ///< What a joining guest said, a payload or a message.
            std::vector<uint16_t> acknowledged;              ///< For a Payload: the sequences of this end's packets that it confirms, each reported once. Welcomes and keep-alives that this end sent by itself are among them.
            Ending                ending = Ending::Goodbye;  ///< For a Leave.
        };

    public:
        Host();

        /// Say goodbye to every peer.
        ~Host();

        Host(const Host& other) = delete;
        Host& operator=(const Host& other) = delete;

        Host(Host && other) = delete;
        Host& operator=(Host && other) = delete;

    public:
        /**
         * @brief Start taking guests on @p port.
         *
         * Anything already open is closed first, as close() does.
         *
         * @param port     0 lets the system pick one, which localPort() then gives.
         * @param protocol A number for what the application speaks. A guest with another is refused with Refusal::Protocol, which is logged once per open().
         * @param backlog  How many datagrams may wait between two update()s, at least one (asserted): the peers, times what each sends a second, times the longest frame that is to lose nothing. The system may give room for fewer, which the first socket of a process to get less logs.
         * @return Whether the socket is open.
         */
        [[nodiscard]] bool open(uint16_t port, uint32_t protocol, size_t backlog = HOST_BACKLOG);

        /**
         * @brief Say goodbye to every peer, forget them without a Leave event, and close.
         *
         * Safe when closed.
         */
        void close();

        /**
         * @brief Move this end's clocks on, and let poll() read as many datagrams as the backlog.
         *
         * Call it once a frame, before poll().
         *
         * @param seconds Wall-clock time, finite and at least zero (asserted). At most KEEPALIVE_SECONDS of it counts as a peer's silence.
         */
        void update(float seconds);

        /**
         * @brief Hand on the next event, reading as many datagrams as that takes.
         *
         * A peer silent past its time-out leaves once the socket is read empty. Before this returns false, a peer whose first packet came gets an empty payload after KEEPALIVE_SECONDS without a send.
         *
         * @param event Filled completely. A field that its kind does not use, and every field when this returns false, has the value of a new Event.
         * @return False when there is nothing more this update.
         */
        bool poll(Event& event);

        /**
         * @brief Admit the guest that @p join names, and send it @p welcome, again for each Hello until it arrives.
         *
         * @param join    The Join that the last poll() handed on (asserted), good until the next update(), poll() or close().
         * @param welcome The application's bytes for the guest. May be null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD.
         * @return The new peer. NO_PEER when the welcome is longer than MAX_PAYLOAD, which is logged once per open(). The Join can then still be answered.
         */
        [[nodiscard]] PeerId admit(const Event& join, const uint8_t* welcome, size_t size);

        /**
         * @brief Turn away the guest that @p join names with Refusal::Host, and tell it @p reason.
         *
         * A reason longer than MAX_PAYLOAD is not sent, which is logged once per open(). The Join can then still be answered.
         *
         * @param join   The Join that the last poll() handed on (asserted), good until the next update(), poll() or close().
         * @param reason The application's bytes. May be null only when @p size is zero (asserted).
         * @param size   At most MAX_PAYLOAD.
         */
        void refuse(const Event& join, const uint8_t* reason, size_t size);

        /**
         * @brief The sequence number that the next send() to @p peer will have, by which an acknowledgement names it.
         *
         * Read it after this frame's polls, because a poll may send a keep-alive, which uses a number. A refused send() uses none.
         *
         * @param peer One of this Host's peers (asserted).
         * @return Zero until the peer's first packet, because send() refuses until then. No acknowledgement names zero.
         */
        uint16_t nextSequence(PeerId peer) const;

        /**
         * @brief Send @p payload to @p peer, with as many of its waiting messages as fit beside it.
         *
         * @param peer    One of this Host's peers (asserted).
         * @param payload The application's bytes. May be null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD.
         * @return False when nothing was sent: before the peer's first packet, for a payload longer than MAX_PAYLOAD, logged once per open(), or when the socket fails, which the socket logs.
         */
        bool send(PeerId peer, const uint8_t* payload, size_t size);

        /**
         * @brief Keep a message for @p peer until it has arrived.
         *
         * Each arrives once, in order.
         *
         * @param peer  One of this Host's peers (asserted).
         * @param bytes The message.
         * @param size  1 to MAX_MESSAGE_BYTES.
         * @return False, and nothing is kept, when the message is empty or too long, or when 32767 messages already wait for the peer, the most whose numbers the wire tells apart.
         */
        [[nodiscard]] bool say(PeerId peer, const uint8_t* bytes, size_t size);

        /// Say goodbye to @p peer, one of this Host's peers (asserted), and forget it without a Leave event.
        void drop(PeerId peer);

        /**
         * @brief Let @p peer, known to be busy, be silent for @p seconds before it leaves.
         *
         * Send a silent peer fewer than 32767 packets. Past half of the sequence numbers, it takes new packets for old ones.
         *
         * @param peer    One of this Host's peers (asserted).
         * @param seconds Finite and at least TIMEOUT_SECONDS (asserted).
         */
        void setTimeout(PeerId peer, float seconds);

        /// How the connection to @p peer, one of this Host's peers (asserted), is doing.
        Link link(PeerId peer) const;

        /// The port this end is bound to, or zero while closed.
        uint16_t localPort() const;

        bool isOpen() const;

    private:
        struct State;

    private:
        std::unique_ptr<State> m_state;
};

} // namespace Vkm::Network
