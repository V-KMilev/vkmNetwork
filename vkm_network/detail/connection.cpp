#include "vkm_network/detail/connection.h"

#include <cfloat>

#include "vkm_network/link.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/sequence.h"

namespace Vkm::Network {

// No float function of glm or the standard library is called here (docs/how-it-works.md, "The same bits on every machine").
namespace {

// The shares that RFC 6298 gives a new trip in the smoothed round trip, and its error in the variation.
constexpr float TRIP_SHARE  = 1.0f / 8.0f;
constexpr float ERROR_SHARE = 1.0f / 4.0f;

constexpr int ACKNOWLEDGED_BEFORE = 32;  ///< The packets before the newest one that a header also acknowledges, one bit each.

} // namespace

void Connection::writeHeader(uint8_t* at) {
    const uint16_t sequence = m_outgoing;
    m_outgoing = sequenceAfter(sequence);
    writeLittleEndian(&at[0], sequence);
    writeLittleEndian(&at[2], m_window.newest);
    writeLittleEndian(&at[4], m_window.seen);

    // Only for a peer that has confirmed nothing for this many packets.
    if (m_sent.size() - m_first == MOST_AHEAD) forgetBefore(m_first + MOST_AHEAD / 2);
    m_sent.push_back({m_clock, false});
}

bool Connection::accept(const uint8_t* header, std::vector<uint16_t>& acknowledged) {
    acknowledged.clear();
    // Kept for refuse(), whether or not this packet is taken.
    m_wasWindow = m_window;

    const auto sequence           = readLittleEndian<uint16_t>(&header[0]);
    const auto acknowledgedNewest = readLittleEndian<uint16_t>(&header[2]);
    const auto acknowledgedBefore = readLittleEndian<uint32_t>(&header[4]);

    const bool heard = m_window.newest != NO_SEQUENCE;
    if (sequence == NO_SEQUENCE || (heard && !isNewerSequence(sequence, m_window.newest))) return false;

    if (heard) {
        // The old newest becomes the bit at the distance. Past the last bit, nothing is known any more. In 64 bits, because shifting a 32-bit value by 32 is undefined.
        const uint16_t advance = static_cast<uint16_t>(sequence - m_window.newest);

        // A wrap skips NO_SEQUENCE, which was never sent and so not missed.
        const uint16_t neverSent = sequence < m_window.newest ? 1 : 0;
        m_window.missed += advance - 1u - neverSent;

        m_window.seen = advance > ACKNOWLEDGED_BEFORE
            ? 0u
            : static_cast<uint32_t>(
                (static_cast<uint64_t>(m_window.seen) << advance) | (uint64_t{1} << (advance - 1))
            );
    }
    m_window.newest = sequence;
    ++m_window.arrived;

    // With nothing acknowledged, the bits mean nothing either.
    if (acknowledgedNewest != NO_SEQUENCE) {
        // Most were confirmed by an earlier header, so the look stays inline and only a new one costs a call.
        const auto confirmIfNew = [&](uint16_t confirmed) {
            const size_t place = placeOf(confirmed);
            if (place < m_sent.size() && !m_sent[place].reported) confirm(place, confirmed, acknowledged);
        };
        confirmIfNew(acknowledgedNewest);
        for (int bit = 0; bit < ACKNOWLEDGED_BEFORE; ++bit) {
            if (acknowledgedBefore & (1u << bit)) confirmIfNew(static_cast<uint16_t>(acknowledgedNewest - (bit + 1)));
        }
        // No later header names one that is further back.
        const size_t newest = placeOf(acknowledgedNewest);
        if (newest < m_sent.size() && newest - m_first > ACKNOWLEDGED_BEFORE) forgetBefore(newest - ACKNOWLEDGED_BEFORE);
    }

    m_silent = 0.0;
    return true;
}

void Connection::refuse() {
    m_window = m_wasWindow;
}

size_t Connection::placeOf(uint16_t sequence) const {
    if (sequence == NO_SEQUENCE) return m_sent.size();
    // How many packets ago it was sent. A wrap skips NO_SEQUENCE.
    size_t ago = static_cast<uint16_t>(m_outgoing - sequence);
    if (sequence > m_outgoing) --ago;
    return ago <= m_sent.size() - m_first ? m_sent.size() - ago : m_sent.size();
}

void Connection::forgetBefore(size_t place) {
    m_first = place;
    // One move for at least as many packets forgotten, so each costs the same however many are in flight.
    if (2 * m_first <= m_sent.size()) return;
    m_sent.erase(m_sent.begin(), m_sent.begin() + static_cast<std::ptrdiff_t>(m_first));
    m_first = 0;
}

void Connection::confirm(size_t place, uint16_t sequence, std::vector<uint16_t>& reported) {
    m_sent[place].reported = true;
    reported.push_back(sequence);
    // Only the newest packet that a datagram confirms is timed, and it comes first. An older one waited longer at the peer for the peer's next send.
    if (reported.size() == 1) recordTrip(m_clock - m_sent[place].at);
}

void Connection::recordTrip(double seconds) {
    // Held to the largest float: two updates of that size pass it, and an infinite trip would smooth to NaN.
    const float  trip  = static_cast<float>(seconds > FLT_MAX ? FLT_MAX : seconds);
    const double since = m_clock - m_timedAt;
    m_timedAt = m_clock;
    if (m_roundTrip <= 0.0f) {
        m_roundTrip = trip;
        m_variation = trip / 2.0f;
        return;
    }
    // The shares are meant for one trip measured in each round trip. Trips that are measured closer together share them, by the shorter trip, so that the short ones after a stall bring the smoothed trip down as fast as they come.
    const float span  = trip < m_roundTrip ? trip : m_roundTrip;
    const float part  = since < span ? static_cast<float>(since) / span : 1.0f;
    const float error = trip - m_roundTrip;
    m_roundTrip += error * part * TRIP_SHARE;
    m_variation += (__builtin_fabsf(error) - m_variation) * part * ERROR_SHARE;
    // A variation finer than the trip's own float says nothing, and would sink into subnormal floats, which are slow.
    if (m_variation < m_roundTrip * FLT_EPSILON) m_variation = 0.0f;
}

void Connection::advance(float seconds) {
    m_clock  += seconds;
    m_silent += seconds > KEEPALIVE_SECONDS ? KEEPALIVE_SECONDS : seconds;
}

} // namespace Vkm::Network
