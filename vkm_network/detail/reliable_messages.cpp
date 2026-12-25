#include "vkm_network/detail/reliable_messages.h"

#include <array>

#include "vkm_network/bit_stream.h"
#include "vkm_network/detail/sequence.h"

namespace Vkm::Network {

namespace {

constexpr uint32_t LENGTH_BITS = 8;  ///< For the number of bytes in one message.
constexpr uint32_t HEADER_BITS = Outbox::NONE_BITS + 16 + Outbox::COUNT_BITS;

static_assert(MAX_MESSAGE_BYTES < (1u << LENGTH_BITS), "a message's length has to fit its field");

} // namespace

bool Outbox::push(const uint8_t* bytes, size_t size) {
    const bool fits = bytes && size > 0 && size <= MAX_MESSAGE_BYTES;
    if (!fits || m_pending.size() >= MOST_WAITING) return false;
    m_pending.push_back({m_next, std::vector<uint8_t>(bytes, bytes + size)});
    m_next = sequenceAfter(m_next);
    return true;
}

size_t Outbox::write(BitWriter& out, size_t budgetBits) const {
    // The count goes first.
    size_t count = 0;
    size_t used  = HEADER_BITS;
    for (const Message& message : m_pending) {
        const size_t cost = LENGTH_BITS + 8u * message.bytes.size();
        if (count == MAX_PER_PACKET || used + cost > budgetBits) break;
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
    // Zero acknowledges nothing, but isNewerSequence() would say that a message numbered 32768 or more is no newer.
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
    const uint32_t count = in.readBits(Outbox::COUNT_BITS);
    if (in.failed() || count == 0) return false;

    // As long as the length field can say.
    std::array<uint8_t, (1u << LENGTH_BITS) - 1> bytes;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t size = in.readBits(LENGTH_BITS);
        if (in.failed() || size == 0) return false;
        for (uint32_t b = 0; b < size; ++b) bytes[b] = in.readU8();
        if (in.failed()) return false;

        // A copy comes before this one, and one after a gap would be out of order.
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
