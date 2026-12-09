#include "vkm_network/detail/reliable_messages.h"

#include <array>

#include "vkm_network/bit_stream.h"
#include "vkm_network/detail/sequence.h"

namespace Vkm::Network {

namespace {

constexpr uint32_t COUNT_BITS  = 7;   ///< Messages in one packet.
constexpr uint32_t LENGTH_BITS = 8;   ///< A message's bytes.
constexpr uint32_t HEADER_BITS = Outbox::NONE_BITS + 16 + COUNT_BITS;
constexpr size_t   MAX_PER_PACKET = (1u << COUNT_BITS) - 1;

static_assert(MAX_MESSAGE_BYTES < (1u << LENGTH_BITS), "a message's length has to fit its field");
static_assert(MESSAGE_WINDOW < 0x8000, "a cumulative acknowledgement must not be read as older");
static_assert(MAX_PER_PACKET >= MESSAGE_WINDOW, "a packet's count has to reach every message waiting");

} // namespace

bool Outbox::push(const uint8_t* bytes, size_t size) {
    const bool fits = bytes && size > 0 && size <= MAX_MESSAGE_BYTES;
    if (!fits || m_pending.size() >= MESSAGE_WINDOW) return false;
    m_pending.push_back({m_next, std::vector<uint8_t>(bytes, bytes + size)});
    m_next = sequenceAfter(m_next);
    return true;
}

size_t Outbox::write(BitWriter& out, size_t budgetBits) const {
    // How many fit, decided before a bit is written, so the count leads them.
    size_t count = 0;
    size_t used  = HEADER_BITS;
    for (const Message& message : m_pending) {
        const size_t cost = LENGTH_BITS + 8u * message.bytes.size();
        if (used + cost > budgetBits) break;
        used += cost;
        ++count;
    }

    out.writeBool(count > 0);
    if (count == 0) return 0;
    out.writeU16(m_pending.front().sequence);
    out.writeBits(static_cast<uint32_t>(count), COUNT_BITS);
    for (size_t i = 0; i < count; ++i) {
        const Message& message = m_pending[i];
        out.writeBits(static_cast<uint32_t>(message.bytes.size()), LENGTH_BITS);
        for (const uint8_t byte : message.bytes) out.writeU8(byte);
    }
    return count;
}

void Outbox::acknowledge(uint16_t newest) {
    // Not left to the comparison, to which a message numbered half the space or more is no newer than zero.
    if (newest == 0) return;
    while (!m_pending.empty()) {
        const uint16_t front = m_pending.front().sequence;
        if (isNewerSequence(front, newest)) break;
        m_pending.pop_front();
    }
}

void Heard::add(const uint8_t* bytes, size_t size) {
    m_bytes.insert(m_bytes.end(), bytes, bytes + size);
    m_ends.push_back(m_bytes.size());
}

void Heard::handOn(std::vector<uint8_t>& out) {
    const size_t begin = m_next == 0 ? 0 : m_ends[m_next - 1];
    out.assign(
        m_bytes.begin() + static_cast<std::ptrdiff_t>(begin),
        m_bytes.begin() + static_cast<std::ptrdiff_t>(m_ends[m_next])
    );
    ++m_next;
}

bool Inbox::read(BitReader& in, Heard& heard) {
    if (!in.readBool()) return !in.failed();
    uint16_t sequence    = in.readU16();
    const uint32_t count = in.readBits(COUNT_BITS);
    // A sender that says messages follow writes at least one.
    if (in.failed() || count == 0) return false;

    // As long as a length field says: read per packet, so it takes no allocation.
    std::array<uint8_t, (1u << LENGTH_BITS) - 1> bytes;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t size = in.readBits(LENGTH_BITS);
        if (in.failed() || size == 0) return false;
        for (uint32_t b = 0; b < size; ++b) bytes[b] = in.readU8();
        if (in.failed()) return false;

        // The next one after the newest handed on, and only that one: a copy is behind it, and one past a gap would arrive out of order.
        if (sequence == sequenceAfter(m_newest) && m_room > 0) {
            m_newest = sequence;
            --m_room;
            heard.add(bytes.data(), size);
        }
        sequence = sequenceAfter(sequence);
    }
    return true;
}

} // namespace Vkm::Network
