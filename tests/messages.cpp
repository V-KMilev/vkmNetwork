// Outbox and Inbox, over packets that may be lost.

#include <cstdint>
#include <vector>

#include "vkm_network/bit_stream.h"
#include "vkm_network/detail/reliable_messages.h"
#include "vkm_network/detail/sequence.h"
#include "vkm_network/udp_socket.h"

#include "vkm_test/check.h"
#include "vkm_test/scratch.h"

namespace {

using namespace Vkm::Network;

using Message = std::vector<uint8_t>;

constexpr size_t PACKET_BITS = UdpSocket::MAX_DATAGRAM * 8;

std::vector<uint8_t> packetFrom(const Outbox& outbox, size_t budgetBits = PACKET_BITS) {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, UdpSocket::MAX_DATAGRAM);
    outbox.write(out, budgetBits);
    return bytes;
}

std::vector<Message> deliver(Inbox& inbox, const std::vector<uint8_t>& bytes, bool* read = nullptr) {
    Heard     heard;
    BitReader in(bytes.data(), bytes.size());
    const bool ok = inbox.read(in, heard);
    if (read) *read = ok;
    std::vector<Message> handed;
    while (heard.waiting()) {
        handed.emplace_back();
        heard.handOn(handed.back());
    }
    return handed;
}

Message numbered(uint32_t number) {
    // Three bytes, so that the first 2^24 messages all differ.
    const auto byte = [number](uint32_t shift) { return static_cast<uint8_t>(number >> shift); };
    return {byte(0), byte(8), byte(16)};
}

Message messageOf(uint32_t number, size_t size) {
    Message message(size);
    for (size_t i = 0; i < size; ++i) message[i] = static_cast<uint8_t>(number * 31u + i);
    return message;
}

} // namespace

TEST("two messages encode to fixed bytes") {
    Outbox        outbox;
    const Message first  = {0x01, 0x02, 0x03};
    const Message second = {0xFF};
    REQUIRE(outbox.push(first.data(), first.size()));
    REQUIRE(outbox.push(second.data(), second.size()));
    // Messages follow, the first is number 1, and there are two. Then each one's length and bytes.
    CHECK(packetFrom(outbox) == (std::vector<uint8_t>{0x03, 0x00, 0x04, 0x03, 0x01, 0x02, 0x03, 0x01, 0xFF}));
}

TEST("messages still arrive once and in order after their numbers wrap") {
    Outbox               outbox;
    Inbox                inbox;
    std::vector<Message> sent;
    std::vector<Message> received;
    // 65535 is not a multiple of seven, so one packet carries both 65535 and the 1 that follows it.
    while (sent.size() < 66000) {
        for (int i = 0; i < 7; ++i) {
            sent.push_back(numbered(static_cast<uint32_t>(sent.size())));
            REQUIRE(outbox.push(sent.back().data(), sent.back().size()));
        }
        for (Message& message : deliver(inbox, packetFrom(outbox))) received.push_back(std::move(message));
        outbox.acknowledge(inbox.acknowledge());
    }
    CHECK(received.size() == sent.size());
    CHECK(received == sent);
    CHECK(outbox.pending() == 0u);
}

TEST("an inbox hands on at most MAX_PER_PACKET messages between two acknowledgements") {
    constexpr uint32_t MOST = Outbox::MAX_PER_PACKET;
    Outbox outbox;
    Inbox  inbox;
    for (uint32_t i = 0; i < 2 * MOST; ++i) {
        const Message message = numbered(i);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    CHECK(deliver(inbox, packetFrom(outbox)).size() == MOST);

    // This sender decides by itself that everything it sent has arrived.
    outbox.acknowledge(static_cast<uint16_t>(MOST));
    CHECK(deliver(inbox, packetFrom(outbox)).empty());

    inbox.acknowledge();
    const std::vector<Message> next = deliver(inbox, packetFrom(outbox));
    REQUIRE(next.size() == MOST);
    CHECK(next.front() == numbered(MOST));
}

TEST("a packet cut inside a message hands on the messages before it and refuses the rest") {
    Outbox outbox;
    Inbox  inbox;
    for (uint32_t i = 1; i <= 2; ++i) {
        const Message message = messageOf(i, 4);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    std::vector<uint8_t> bytes = packetFrom(outbox);
    bytes.pop_back();

    bool read = true;
    CHECK(deliver(inbox, bytes, &read) == std::vector<Message>{messageOf(1, 4)});
    CHECK(!read);
}

TEST("messages that do not decode are refused") {
    Inbox inbox;
    bool read = true;
        // Not even the bit that says whether messages follow.
    CHECK(deliver(inbox, std::vector<uint8_t>{}, &read).empty());
    CHECK(!read);

    // Messages follow, and then the packet ends.
    CHECK(deliver(inbox, std::vector<uint8_t>{0x01}, &read).empty());
    CHECK(!read);

    // A message of zero bytes.
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 16);
    out.writeBool(true);
    out.writeU16(1);
    out.writeBits(1, 7);
    out.writeBits(0, 8);
    CHECK(deliver(inbox, bytes, &read).empty());
    CHECK(!read);

    // Messages follow, and there are zero of them.
    bytes.clear();
    BitWriter none(bytes, 16);
    none.writeBool(true);
    none.writeU16(1);
    none.writeBits(0, 7);
    read = true;
    deliver(inbox, bytes, &read);
    CHECK(!read);
    CHECK(inbox.acknowledge() == 0);
}
