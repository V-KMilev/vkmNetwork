// Outbox and Inbox: messages that must arrive, once each and in order, over packets that may not.

#include <cstdint>
#include <random>
#include <vector>

#include "vkm_network/bit_stream.h"
#include "vkm_network/detail/reliable_messages.h"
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

// Three low bytes, so the first 2^24 all differ.
Message numbered(uint32_t number) {
    const auto byte = [number](uint32_t shift) { return static_cast<uint8_t>(number >> shift); };
    return {byte(0), byte(8), byte(16)};
}

Message messageOf(uint32_t number, size_t size) {
    Message message(size);
    for (size_t i = 0; i < size; ++i) message[i] = static_cast<uint8_t>(number * 31u + i);
    return message;
}

} // namespace

TEST("through loss, duplication and reordering, every message arrives once and in order") {
    // mt19937's output is fixed by the standard; its draws are taken raw, as a distribution's are not.
    std::mt19937 random(20261112u);
    Outbox       outbox;
    Inbox        inbox;

    std::vector<Message>              sent;
    std::vector<Message>              received;
    std::vector<std::vector<uint8_t>> inFlight;
    const auto take = [&](const std::vector<uint8_t>& bytes) {
        bool read = false;
        for (Message& message : deliver(inbox, bytes, &read)) received.push_back(std::move(message));
        CHECK(read);
    };

    for (int tick = 0; tick < 3000; ++tick) {
        for (uint32_t count = random() % 4; count > 0; --count) {
            const Message message = messageOf(static_cast<uint32_t>(sent.size()), 1 + random() % 60);
            if (outbox.push(message.data(), message.size())) sent.push_back(message);
        }

        // Each packet dropped one time in four and sent again one time in eight, drawn apart, and those in flight taken in any order.
        const std::vector<uint8_t> bytes = packetFrom(outbox);
        if (random() % 4 != 0) inFlight.push_back(bytes);
        if (random() % 8 == 0) inFlight.push_back(bytes);
        while (!inFlight.empty() && random() % 3 != 0) {
            const size_t pick = random() % inFlight.size();
            take(inFlight[pick]);
            inFlight.erase(inFlight.begin() + static_cast<std::ptrdiff_t>(pick));
        }

        // The acknowledgement back, lost a third of the time.
        const uint16_t newest = inbox.acknowledge();
        if (random() % 3 != 0) outbox.acknowledge(newest);
    }
    // Each round hands on the oldest at least, so MESSAGE_WINDOW of them empty any outbox.
    for (size_t round = 0; round < MESSAGE_WINDOW && outbox.pending() > 0; ++round) {
        take(packetFrom(outbox));
        outbox.acknowledge(inbox.acknowledge());
    }

    CHECK(outbox.pending() == 0u);
    CHECK(sent.size() > 2000u);
    CHECK(received.size() == sent.size());
    CHECK(received == sent);
}

TEST("a packet of messages is the same bytes on every machine") {
    Outbox        outbox;
    const Message first  = {0x01, 0x02, 0x03};
    const Message second = {0xFF};
    REQUIRE(outbox.push(first.data(), first.size()));
    REQUIRE(outbox.push(second.data(), second.size()));
    // Messages follow, from sequence 1, two of them; each its length, then its bytes.
    CHECK(packetFrom(outbox) == (std::vector<uint8_t>{0x03, 0x00, 0x04, 0x03, 0x01, 0x02, 0x03, 0x01, 0xFF}));
}

TEST("a message past one the inbox has not had is not handed on, and is once the sender says them all, in order") {
    Outbox outbox;
    Inbox  inbox;
    for (uint32_t i = 1; i <= 3; ++i) {
        const Message message = messageOf(i, 4);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    const std::vector<uint8_t> all = packetFrom(outbox);

    // A sender that takes the first two as had before they are: its next packet starts past them.
    outbox.acknowledge(2);
    const std::vector<uint8_t> third = packetFrom(outbox);
    bool read = false;
    CHECK(deliver(inbox, third, &read).empty());
    CHECK(read);
    CHECK(inbox.acknowledge() == 0);

    CHECK(deliver(inbox, all) == (std::vector<Message>{messageOf(1, 4), messageOf(2, 4), messageOf(3, 4)}));
    CHECK(deliver(inbox, third).empty());
}

TEST("an empty message, one past MAX_MESSAGE_BYTES, and one past MESSAGE_WINDOW waiting are refused and nothing kept") {
    Outbox        outbox;
    const Message longest(MAX_MESSAGE_BYTES, 0x11);
    const Message tooLong(MAX_MESSAGE_BYTES + 1, 0x22);
    CHECK(!outbox.push(nullptr, 0));
    CHECK(!outbox.push(longest.data(), 0));
    CHECK(!outbox.push(nullptr, 4));
    CHECK(!outbox.push(tooLong.data(), tooLong.size()));
    CHECK(outbox.pending() == 0u);

    CHECK(outbox.push(longest.data(), longest.size()));
    for (uint32_t i = 1; i < MESSAGE_WINDOW; ++i) {
        const Message message = messageOf(i, 3);
        CHECK(outbox.push(message.data(), message.size()));
    }
    const Message past = messageOf(999, 3);
    CHECK(!outbox.push(past.data(), past.size()));
    CHECK(outbox.pending() == MESSAGE_WINDOW);

    // What arrives is what was kept: the longest first, the refused one nowhere.
    Inbox                inbox;
    std::vector<Message> handed;
    for (size_t round = 0; round < MESSAGE_WINDOW && handed.size() < MESSAGE_WINDOW; ++round) {
        for (Message& message : deliver(inbox, packetFrom(outbox))) handed.push_back(std::move(message));
        outbox.acknowledge(inbox.acknowledge());
    }
    REQUIRE(handed.size() == MESSAGE_WINDOW);
    CHECK(handed.front() == longest);
    CHECK(handed.back() == messageOf(MESSAGE_WINDOW - 1, 3));
    CHECK(outbox.pending() == 0u);
}

TEST("a write with too little budget writes the one bit that says none follow") {
    Outbox        outbox;
    const Message message = messageOf(1, 10);
    REQUIRE(outbox.push(message.data(), message.size()));

    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, UdpSocket::MAX_DATAGRAM);
    CHECK(outbox.write(out, 40) == 0u);
    CHECK(out.bitCount() == Outbox::NONE_BITS);

    Inbox inbox;
    bool read = false;
    CHECK(deliver(inbox, bytes, &read).empty());
    CHECK(read);
    CHECK(outbox.pending() == 1u);

    // With room, it goes.
    CHECK(deliver(inbox, packetFrom(outbox)) == std::vector<Message>{message});
}

TEST("a write takes the oldest messages its budget holds, to the bit, and stops at the first that does not fit") {
    Outbox two;
    Outbox three;
    // Each shorter than the one before, so the third would fit where the second does not.
    for (uint32_t i = 0; i < 3; ++i) {
        const Message message = messageOf(i, 7 - i);
        if (i < 2) REQUIRE(two.push(message.data(), message.size()));
        REQUIRE(three.push(message.data(), message.size()));
    }
    // What the first two take, as the writer counts it.
    std::vector<uint8_t> measured;
    BitWriter            measure(measured, UdpSocket::MAX_DATAGRAM);
    REQUIRE(two.write(measure, PACKET_BITS) == 2u);
    const size_t twoBits = measure.bitCount();

    std::vector<uint8_t> exact;
    BitWriter            fits(exact, UdpSocket::MAX_DATAGRAM);
    CHECK(three.write(fits, twoBits) == 2u);
    CHECK(fits.bitCount() == twoBits);

    std::vector<uint8_t> tight;
    BitWriter            under(tight, UdpSocket::MAX_DATAGRAM);
    CHECK(three.write(under, twoBits - 1) == 1u);
    CHECK(under.bitCount() < twoBits);
}

TEST("messages are numbered on across the 16-bit wrap, past zero, and arrive once and in order") {
    Outbox               outbox;
    Inbox                inbox;
    std::vector<Message> sent;
    std::vector<Message> received;
    // Seven a packet: 65535 is no multiple of seven, so one packet carries 65535 and the 1 after it.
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

TEST("an acknowledgement of zero, which an inbox sends before it has any, drops nothing, however far the numbering has got") {
    Outbox        outbox;
    const Message message = messageOf(1, 3);
    // Numbered on to 40001, past half the 16-bit space, where zero would read as the newer.
    for (uint16_t sequence = 1; sequence <= 40000; ++sequence) {
        REQUIRE(outbox.push(message.data(), message.size()));
        outbox.acknowledge(sequence);
    }
    REQUIRE(outbox.push(message.data(), message.size()));
    outbox.acknowledge(0);
    CHECK(outbox.pending() == 1u);
}

TEST("the inbox hands on at most MESSAGE_WINDOW between two acknowledgements") {
    Outbox outbox;
    Inbox  inbox;
    for (uint32_t i = 0; i < MESSAGE_WINDOW; ++i) {
        const Message message = messageOf(i, 2);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    CHECK(deliver(inbox, packetFrom(outbox)).size() == MESSAGE_WINDOW);

    // A sender that takes its own word for what arrived - all it sent, numbered from 1 - and sends a window more.
    outbox.acknowledge(static_cast<uint16_t>(MESSAGE_WINDOW));
    for (uint32_t i = 0; i < MESSAGE_WINDOW; ++i) {
        const Message message = messageOf(100 + i, 2);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    CHECK(deliver(inbox, packetFrom(outbox)).empty());

    inbox.acknowledge();
    const std::vector<Message> next = deliver(inbox, packetFrom(outbox));
    REQUIRE(next.size() == MESSAGE_WINDOW);
    CHECK(next.front() == messageOf(100, 2));
}

TEST("a packet cut inside a message hands on the ones before it and refuses the rest") {
    Outbox outbox;
    Inbox  inbox;
    for (uint32_t i = 1; i <= 2; ++i) {
        const Message message = messageOf(i, 4);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    std::vector<uint8_t> bytes = packetFrom(outbox);
    // The second message's last byte gone.
    bytes.pop_back();

    bool read = true;
    CHECK(deliver(inbox, bytes, &read) == std::vector<Message>{messageOf(1, 4)});
    CHECK(!read);
}

TEST("messages that do not decode are refused") {
    Inbox inbox;
    bool read = true;
    // A packet that ends before the bit that says whether any follow.
    CHECK(deliver(inbox, std::vector<uint8_t>{}, &read).empty());
    CHECK(!read);

    // A packet that says messages follow, then ends.
    CHECK(deliver(inbox, std::vector<uint8_t>{0x01}, &read).empty());
    CHECK(!read);

    // A message of no bytes is not one a sender writes.
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 16);
    out.writeBool(true);
    out.writeU16(1);
    out.writeBits(1, 7);
    out.writeBits(0, 8);
    CHECK(deliver(inbox, bytes, &read).empty());
    CHECK(!read);

    // Nor is a packet that says messages follow and counts none.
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
