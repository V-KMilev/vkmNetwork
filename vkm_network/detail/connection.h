#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Vkm::Network {

/**
 * @brief One end of one conversation: sequencing, acknowledgement and timing, on the 8-byte header each of its packets carries.
 *
 * See docs/how-it-works.md, "The connection", for what a header carries and why.
 */
class Connection {
    public:
        static constexpr size_t HEADER_BYTES = 8;  ///< Bytes of header on every packet.

        static constexpr uint16_t NO_SEQUENCE = 0;  ///< The sequence nothing sends, so a header can say "nothing heard".

    public:
        Connection() = default;
        ~Connection() = default;

        Connection(const Connection& other) = delete;
        Connection& operator=(const Connection& other) = delete;

        Connection(Connection && other) = default;
        Connection& operator=(Connection && other) = default;

    public:
        /// Write the header of the next packet at @p at, HEADER_BYTES of them, and remember when it went for timing its acknowledgement.
        void writeHeader(uint8_t* at);

        /**
         * @brief Take the header of a datagram the caller has proven this peer's.
         *
         * @param header       The HEADER_BYTES a writeHeader() at the peer wrote.
         * @param acknowledged Filled with the sequences this datagram confirms among the 255 this end sent last, each at most once; cleared first.
         * @return False when it is numbered NO_SEQUENCE, or is no newer than one already seen.
         */
        bool accept(const uint8_t* header, std::vector<uint16_t>& acknowledged);

        /**
         * @brief Put back the window the last accept() moved, for a payload that would not decode, so the peer says it again.
         *
         * What that accept() acknowledged stays reported, and the silence it ended stays ended. After an accept() that answered false, it does nothing.
         */
        void refuse();

        /// Move this end's clock, which times each trip, on by @p seconds of wall clock, a time as isTime() says, and the silence timer by as much up to MAX_SILENCE_PER_UPDATE.
        void advance(float seconds);

        /**
         * @brief Whether the peer has been silent longer than @p after seconds.
         *
         * @param after Silence allowed, in seconds: TIMEOUT_SECONDS unless the caller knows the peer is busy.
         */
        bool timedOut(float after) const { return m_silent > after; }

        /// The sequence writeHeader() will stamp on the next packet, for a sender that must remember what that packet claimed.
        uint16_t nextSequence() const { return m_outgoing; }

        /**
         * @brief Round trip, smoothed.
         *
         * @return Seconds; zero until a trip longer than zero has been timed.
         */
        float roundTrip() const { return m_roundTrip; }

        /**
         * @brief What fraction of the peer's packets were not taken, so far.
         *
         * Counted from gaps in its sequence numbering after the first packet taken, a refused one among them; zero until something arrives.
         *
         * @return Not taken over sent, in [0, 1).
         */
        float lossFraction() const {
            const uint64_t seen = m_window.arrived + m_window.missed;
            return seen == 0 ? 0.0f : static_cast<float>(m_window.missed) / static_cast<float>(seen);
        }

        /// How much the round trip varies, in seconds, smoothed the same way.
        float roundTripVariation() const { return m_variation; }

    private:
        /// What this end has heard of the peer: what accept() moves and refuse() puts back.
        struct Window {
            uint16_t newest  = NO_SEQUENCE;  ///< Newest sequence seen from the peer; NO_SEQUENCE before any.
            uint32_t seen    = 0;            ///< The thirty-two before it, one bit each.
            uint64_t arrived = 0;            ///< Packets from the peer taken and not refused.
            uint64_t missed  = 0;            ///< Sequences its numbering stepped over, never taken.
        };

        /// When one recent packet went out, to time its acknowledgement.
        struct Sent {
            uint16_t sequence = NO_SEQUENCE;  ///< NO_SEQUENCE for a slot that holds none.
            double   sentAt   = 0.0;          ///< This end's clock when it went out.
        };

        static constexpr size_t SENT_REMEMBERED = 255;  ///< Packets remembered to time; it divides the 65535 sequences sent, so a slot holds across the wrap.

    private:
        void recordTrip(uint16_t acknowledged, std::vector<uint16_t>& reported);

    private:
        uint16_t m_outgoing = NO_SEQUENCE + 1;  ///< Next sequence this end will send.

        Window m_window;
        Window m_wasWindow;  ///< The window before the last accept, for refuse().

        double m_clock  = 0.0;  ///< Seconds advanced since it was made: what a trip is timed against.
        double m_silent = 0.0;  ///< Seconds of silence since accept() last took a packet, as advance() counts them: in double, so a time-out of a week still passes within a frame of it.

        float m_roundTrip = 0.0f;
        float m_variation = 0.0f;

        std::array<Sent, SENT_REMEMBERED> m_sent;  ///< Each at its sequence modulo SENT_REMEMBERED.
};

} // namespace Vkm::Network
