#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "vkm_network/address.h"
#include "vkm_network/link.h"

namespace Vkm::Network {

using PeerId = uint64_t;  ///< One of a Host's peers, from admit() until it leaves; never named again by that Host.

constexpr PeerId NO_PEER = 0;

/**
 * @brief The end guests join: it proves each guest's address, lets the application vet it, and keeps a connection to each it admits.
 *
 * Once a frame: update(), then poll() until it answers false, then the sends. A guest is challenged until it echoes a token, so a forged address is told only a Challenge and costs nothing kept; one speaking another protocol is refused here; every other is handed on as a Join, which admit() or refuse() answers. Each peer's datagrams are proven by its token before its connection sees them, and a peer silent past its time-out, or saying goodbye, leaves. See docs/how-it-works.md, "The endpoints".
 */
class Host {
    public:
        /// What poll() hands on; a caller keeps one across calls, so its buffers are reused.
        struct Event {
            enum class Kind : uint8_t {
                Join,     ///< A guest proved its address and asks to join, saying bytes: admit() or refuse() answers it before the next update(), poll() or close(), or not at all. Unanswered, nothing is kept, and its next Hello asks again, every Guest::HELLO_SECONDS: the guest gives up after TIMEOUT_SECONDS of silence since it connected.
                Payload,  ///< A peer's payload, empty for a keep-alive, and which packets of this end's it acknowledges.
                Message,  ///< A peer's message: each once, in the order it said them, after the payload of the datagram that brought it; messages are not ordered with payloads.
                Leave,    ///< A peer is gone, as ending says; its id names nothing from now.
            };

            Kind                  kind   = Kind::Join;
            PeerId                peer   = NO_PEER;          ///< Whose; none for a Join.
            Address               from;                      ///< Where a Join came from.
            std::vector<uint8_t>  bytes;                     ///< A Join's hello, a payload or a message.
            std::vector<uint16_t> acknowledged;              ///< A Payload's: which of this end's packets it confirms, each once, by sequence: what nextSequence() named, and the Welcomes and keep-alives this end sent of its own.
            Ending                ending = Ending::Goodbye;  ///< A Leave's.
        };

    public:
        Host();

        /// Says goodbye to every peer.
        ~Host();

        Host(const Host& other) = delete;
        Host& operator=(const Host& other) = delete;

        Host(Host && other) = delete;
        Host& operator=(Host && other) = delete;

    public:
        /**
         * @brief Take guests on @p port, under a fresh key for its tokens, closing first what was open as close() does.
         *
         * @param port     The port to bind; 0 for one the system picks, which localPort() says.
         * @param protocol What the application speaks: a guest saying another is refused with Refusal::Protocol, said once an opening.
         * @return Whether the socket is open.
         */
        [[nodiscard]] bool open(uint16_t port, uint32_t protocol);

        /// Say goodbye to every peer, forget them with no Leave, and close; safe when closed.
        void close();

        /// Move this end's clocks on by @p seconds of wall clock, finite and at least zero (asserted), of which at most MAX_SILENCE_PER_UPDATE count as a peer's silence, and let poll() read MAX_READS_PER_UPDATE more datagrams: once a frame, before poll().
        void update(float seconds);

        /**
         * @brief Hand on the next event, reading datagrams as it needs.
         *
         * Once the socket is empty, or this update's reads are spent, each peer silent past its time-out leaves, and each whose Welcome arrived and to which this end has sent nothing for KEEPALIVE_SECONDS is sent an empty payload.
         *
         * @param event Filled whole: what its kind does not use, and all of it when this returns false, reads as a new Event's.
         * @return False when nothing more comes this update.
         */
        bool poll(Event& event);

        /**
         * @brief Seat the guest @p join names, telling it @p welcome.
         *
         * The welcome is said again to each Hello the guest repeats until its first packet shows it arrived.
         *
         * @param join    The Join the last poll() handed on, before the next update(), poll() or close() (asserted): one held longer may name a guest that has given up, or holds a seat by then.
         * @param welcome The application's bytes for the guest's Welcome; null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD.
         * @return The new peer; NO_PEER for a welcome past MAX_PAYLOAD (said once an opening), which leaves the Join to answer.
         */
        [[nodiscard]] PeerId admit(const Event& join, const uint8_t* welcome, size_t size);

        /**
         * @brief Turn away the guest @p join names, telling it @p reason, with Refusal::Host; nothing is kept.
         *
         * Nothing is sent for a reason past MAX_PAYLOAD (said once an opening), which leaves the Join to answer.
         *
         * @param join   The Join the last poll() handed on, before the next update(), poll() or close() (asserted).
         * @param reason The application's bytes; null only when @p size is zero (asserted).
         * @param size   At most MAX_PAYLOAD.
         */
        void refuse(const Event& join, const uint8_t* reason, size_t size);

        /**
         * @brief The sequence the next send() to @p peer goes out as, which an acknowledgement names: for a sender that must remember what that packet claimed.
         *
         * Zero until @p peer's first packet shows its Welcome arrived, as send() refuses until then: no acknowledgement names zero. A send refused for its size goes out as nothing, and its number goes to the next packet. Read after this frame's polls: a poll may send a keep-alive, which takes the number.
         *
         * @param peer A peer of this Host's (asserted).
         */
        uint16_t nextSequence(PeerId peer) const;

        /**
         * @brief Send @p peer @p payload, with the messages kept for it that fit in the room it leaves.
         *
         * @param peer    A peer of this Host's (asserted).
         * @param payload The application's bytes; null only when @p size is zero (asserted).
         * @param size    At most MAX_PAYLOAD.
         * @return False until @p peer's first packet shows its Welcome arrived, as a guest takes no Data before it, past MAX_PAYLOAD (said once an opening), or when the socket would not send it, which it says.
         */
        bool send(PeerId peer, const uint8_t* payload, size_t size);

        /**
         * @brief Keep a message for @p peer: it rides every packet sent to it, as many as fit, until @p peer says it has it, and arrives once, in order.
         *
         * @param peer  A peer of this Host's (asserted).
         * @param bytes The message.
         * @param size  1 to MAX_MESSAGE_BYTES.
         * @return False, keeping nothing, when it is empty or too long, or MESSAGE_WINDOW are waiting for @p peer.
         */
        [[nodiscard]] bool say(PeerId peer, const uint8_t* bytes, size_t size);

        /// Say goodbye to @p peer, a peer of this Host's (asserted), and forget it, with no Leave: the application chose it.
        void drop(PeerId peer);

        /**
         * @brief Allow @p peer @p seconds of silence before it leaves, finite and at least TIMEOUT_SECONDS (asserted): for one known to be busy, as loading.
         *
         * While silent it may be sent fewer than 32768 packets: past half the sequence space it reads every later one as old.
         *
         * @param peer A peer of this Host's (asserted).
         */
        void setTimeout(PeerId peer, float seconds);

        /// How the connection to @p peer, a peer of this Host's (asserted), is doing.
        Link link(PeerId peer) const;

        /// The port this is bound to; zero while closed.
        uint16_t localPort() const;

        bool isOpen() const;

    private:
        struct State;

    private:
        std::unique_ptr<State> m_state;
};

} // namespace Vkm::Network
