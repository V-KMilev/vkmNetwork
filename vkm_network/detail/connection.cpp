#include "vkm_network/detail/connection.h"

#include <cfloat>

#include "vkm_network/link.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/sequence.h"

namespace Vkm::Network {

namespace {

constexpr float TRIP_SMOOTHING = 0.1f;  ///< How much of a new measurement the round trip takes.

} // namespace

void Connection::writeHeader(uint8_t* at) {
    const uint16_t sequence = m_outgoing;
    m_outgoing = sequenceAfter(sequence);
    writeLittleEndian(&at[0], sequence);
    writeLittleEndian(&at[2], m_window.newest);
    writeLittleEndian(&at[4], m_window.seen);

    m_sent[sequence % SENT_REMEMBERED] = {sequence, m_clock};
}

bool Connection::accept(const uint8_t* header, std::vector<uint16_t>& acknowledged) {
    acknowledged.clear();
    // Kept for refuse(), whether or not this one is taken.
    m_wasWindow = m_window;

    const auto sequence           = readLittleEndian<uint16_t>(&header[0]);
    const auto acknowledgedNewest = readLittleEndian<uint16_t>(&header[2]);
    const auto acknowledgedBefore = readLittleEndian<uint32_t>(&header[4]);

    const bool heard = m_window.newest != NO_SEQUENCE;
    if (sequence == NO_SEQUENCE || (heard && !isNewerSequence(sequence, m_window.newest))) return false;

    if (heard) {
        // Shift and mark the old newest; at exactly 32 it is the last bit, past that nothing is knowable. In 64 bits: a 32-bit shift by 32 is UB.
        const uint16_t advance = static_cast<uint16_t>(sequence - m_window.newest);

        // Across the wrap it steps over NO_SEQUENCE, which nothing sent.
        const uint16_t neverSent = sequence < m_window.newest ? 1 : 0;
        m_window.missed += advance - 1u - neverSent;

        m_window.seen = advance > 32
            ? 0u
            : static_cast<uint32_t>(
                (static_cast<uint64_t>(m_window.seen) << advance) | (uint64_t{1} << (advance - 1))
            );
    }
    m_window.newest = sequence;
    ++m_window.arrived;

    // Nothing acknowledged, window included: timing or reporting it would invent a trip and confirm a packet never received.
    if (acknowledgedNewest != NO_SEQUENCE) {
        recordTrip(acknowledgedNewest, acknowledged);
        for (int bit = 0; bit < 32; ++bit) {
            if (acknowledgedBefore & (1u << bit)) {
                recordTrip(static_cast<uint16_t>(acknowledgedNewest - (bit + 1)), acknowledged);
            }
        }
    }

    m_silent = 0.0;
    return true;
}

void Connection::refuse() {
    m_window = m_wasWindow;
}

void Connection::recordTrip(uint16_t acknowledged, std::vector<uint16_t>& reported) {
    Sent& sent = m_sent[acknowledged % SENT_REMEMBERED];
    // Not there: never sent, reported already, or its slot taken by a newer one.
    if (acknowledged == NO_SEQUENCE || sent.sequence != acknowledged) return;

    sent.sequence = NO_SEQUENCE;
    reported.push_back(acknowledged);
    // Only the newest a datagram newly acknowledges, the first reported: an older one waited longer at the peer for its next send.
    if (reported.size() > 1) return;

    // Held to a float: two updates of the largest float pass it, and an infinite trip would smooth to NaN. Not the standard library's or glm's: a build that does not inline one may link a consumer's copy, compiled under its flags.
    const double elapsed = m_clock - sent.sentAt;
    const float  trip    = static_cast<float>(elapsed > FLT_MAX ? FLT_MAX : elapsed);
    if (m_roundTrip <= 0.0f) {
        m_roundTrip = trip;
        m_variation = 0.0f;
        return;
    }
    const float error = trip - m_roundTrip;
    m_roundTrip += error * TRIP_SMOOTHING;
    // Not the standard library's or glm's: a build that does not inline one may link a consumer's copy, compiled under its flags.
    m_variation += (__builtin_fabsf(error) - m_variation) * TRIP_SMOOTHING;
}

void Connection::advance(float seconds) {
    m_clock  += seconds;
    // Not the standard library's or glm's: a build that does not inline one may link a consumer's copy, compiled under its flags.
    m_silent += seconds > MAX_SILENCE_PER_UPDATE ? MAX_SILENCE_PER_UPDATE : seconds;
}

} // namespace Vkm::Network
