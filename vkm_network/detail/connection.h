#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Vkm::Network {

/**
 * @brief The sequence numbers, acknowledgements and timing of one end of one conversation.
 *
 * See docs/how-it-works.md, "The connection".
 */
class Connection {
    public:
        static constexpr size_t HEADER_BYTES = 8;  ///< On every packet.

        static constexpr uint16_t NO_SEQUENCE = 0;  ///< No packet has it, so a header can say "nothing heard".

    public:
        Connection() = default;
        ~Connection() = default;

        Connection(const Connection& other) = delete;
        Connection& operator=(const Connection& other) = delete;

        Connection(Connection && other) = default;
        Connection& operator=(Connection && other) = default;

    public:
        /// Write the next packet's header into the HEADER_BYTES at @p at, and remember when it was sent.
        void writeHeader(uint8_t* at);

        /**
         * @brief Take the header of a datagram that the caller has proven to come from this peer.
         *
         * @param header       The HEADER_BYTES that writeHeader() wrote at the peer.
         * @param acknowledged Cleared, then filled with the sequences that this datagram confirms, each reported at most once. At least the last MOST_AHEAD / 2 packets can be.
         * @return False when the packet is numbered NO_SEQUENCE, or is no newer than one already seen.
         */
        bool accept(const uint8_t* header, std::vector<uint16_t>& acknowledged);

        /**
         * @brief Undo what the last accept() changed in the window, for a payload that would not decode, so that the peer sends its content again.
         *
         * What that accept() acknowledged stays reported, and the silence it ended stays ended. After an accept() that returned false, this does nothing.
         */
        void refuse();

        /**
         * @brief Move this end's clock on by @p seconds, a time that isTime() accepts.
         *
         * The peer's silence grows by at most KEEPALIVE_SECONDS of it.
         */
        void advance(float seconds);

        /**
         * @brief Whether the peer has been silent for longer than @p after.
         *
         * @param after In seconds.
         */
        bool timedOut(float after) const { return m_silent > after; }

        /// The sequence that writeHeader() will give the next packet.
        uint16_t nextSequence() const { return m_outgoing; }

        /**
         * @brief The smoothed round trip.
         *
         * @return Seconds, or zero until a trip longer than zero has been timed.
         */
        float roundTrip() const { return m_roundTrip; }

        /// The peer's packets taken and not refused.
        uint64_t packetsTaken() const { return m_window.arrived; }

        /**
         * @brief The peer's packets never taken, counted from the gaps after the first one taken.
         *
         * A refused packet counts as one.
         */
        uint64_t packetsMissed() const { return m_window.missed; }

        /// How much the round trip varies, in seconds, smoothed as the round trip is.
        float roundTripVariation() const { return m_variation; }

    private:
        /**
         * @brief What this end has heard from the peer.
         *
         * accept() moves it and refuse() puts it back.
         */
        struct Window {
            uint16_t newest  = NO_SEQUENCE;  ///< The newest sequence seen from the peer.
            uint32_t seen    = 0;            ///< Which of the 32 sequences before newest were seen, one bit each.
            uint64_t arrived = 0;            ///< The packets taken and not refused.
            uint64_t missed  = 0;            ///< The sequences skipped and never taken.
        };

        /// A packet that this end sent and that may still be acknowledged.
        struct Sent {
            double at       = 0.0;    ///< By m_clock.
            bool   reported = false;  ///< Whether an acknowledgement of it was reported.
        };

    private:
        /// The place in m_sent of the packet numbered @p sequence, or m_sent's size when it may not be acknowledged any more.
        size_t placeOf(uint16_t sequence) const;

        /// Let the packets before @p place go, which no header can name any more.
        void forgetBefore(size_t place);

        /// Report the packet numbered @p sequence, at @p place in m_sent, which was not reported yet.
        void confirm(size_t place, uint16_t sequence, std::vector<uint16_t>& reported);

        void recordTrip(double seconds);

    private:
        uint16_t m_outgoing = NO_SEQUENCE + 1;  ///< The sequence of the next packet.

        Window m_window;
        Window m_wasWindow;  ///< The window before the last accept(), for refuse().

        double m_clock  = 0.0;  ///< Seconds since this was made.
        double m_silent = 0.0;  ///< Seconds since accept() last took a packet, as advance() counts them. A double, so that frames still add up at a time-out of a week.

        float  m_roundTrip = 0.0f;
        float  m_variation = 0.0f;
        double m_timedAt   = 0.0;  ///< When m_roundTrip last took a trip, by m_clock.

        std::vector<Sent> m_sent;       ///< The last packets sent, without a gap and the newest last.
        size_t            m_first = 0;  ///< Where those that may still be acknowledged start in m_sent. Those before it leave once they are more than half.
};

} // namespace Vkm::Network
