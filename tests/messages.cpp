// Outbox and Inbox, over packets that may be lost.

#include <cstdint>
#include <vector>

#include "vkm_network/bit_stream.h"
#include "vkm_network/detail/reliable_messages.h"
#include "vkm_network/udp_socket.h"

#include "vkm_test/check.h"

namespace {

using namespace Vkm::Network;

using Message = std::vector<uint8_t>;

std::vector<uint8_t> packetFrom(const Outbox& outbox) {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, UdpSocket::MAX_DATAGRAM);
    outbox.write(out, 8 * UdpSocket::MAX_DATAGRAM);
    return bytes;
}

std::vector<Message> deliver(Inbox& inbox, const std::vector<uint8_t>& bytes) {
    Heard     heard;
    BitReader in(bytes.data(), bytes.size());
    REQUIRE(inbox.read(in, heard));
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
