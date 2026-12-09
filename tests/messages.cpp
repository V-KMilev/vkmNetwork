// Outbox and Inbox, over packets that may be lost.

#include <cstdint>
#include <random>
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

TEST("every message arrives once and in order through loss, copies and reordering") {
    // The standard fixes the output of mt19937, but not that of a distribution.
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

        // One packet in four is dropped, one in eight comes twice, and they are taken in any order.
        const std::vector<uint8_t> bytes = packetFrom(outbox);
        if (random() % 4 != 0) inFlight.push_back(bytes);
        if (random() % 8 == 0) inFlight.push_back(bytes);
        while (!inFlight.empty() && random() % 3 != 0) {
            const size_t pick = random() % inFlight.size();
            take(inFlight[pick]);
            inFlight.erase(inFlight.begin() + static_cast<std::ptrdiff_t>(pick));
        }

        // The acknowledgement is lost a third of the time.
        const uint16_t newest = inbox.acknowledge();
        if (random() % 3 != 0) outbox.acknowledge(newest);
    }
    // Each round hands on at least the oldest message.
    for (size_t rounds = outbox.pending(); rounds > 0; --rounds) {
        take(packetFrom(outbox));
        outbox.acknowledge(inbox.acknowledge());
    }

    CHECK(outbox.pending() == 0u);
    CHECK(sent.size() > 2000u);
    CHECK(received.size() == sent.size());
    CHECK(received == sent);
}

TEST("two messages encode to fixed bytes") {
    Outbox        outbox;
    const Message first  = {0x01, 0x02, 0x03};
    const Message second = {0xFF};
    REQUIRE(outbox.push(first.data(), first.size()));
    REQUIRE(outbox.push(second.data(), second.size()));
    // Messages follow, the first is number 1, and there are two. Then each one's length and bytes.
    CHECK(packetFrom(outbox) == (std::vector<uint8_t>{0x03, 0x00, 0x04, 0x03, 0x01, 0x02, 0x03, 0x01, 0xFF}));
}

TEST("a message that comes too early is not handed on until those before it have come") {
    Outbox outbox;
    Inbox  inbox;
    for (uint32_t i = 1; i <= 3; ++i) {
        const Message message = messageOf(i, 4);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    const std::vector<uint8_t> all = packetFrom(outbox);

    // This sender wrongly believes that the first two messages arrived.
    outbox.acknowledge(2);
    const std::vector<uint8_t> third = packetFrom(outbox);
    bool read = false;
    CHECK(deliver(inbox, third, &read).empty());
    CHECK(read);
    CHECK(inbox.acknowledge() == 0);

    CHECK(deliver(inbox, all) == (std::vector<Message>{messageOf(1, 4), messageOf(2, 4), messageOf(3, 4)}));
    CHECK(deliver(inbox, third).empty());
}

TEST("an outbox refuses a message that is empty, too long or past MOST_WAITING") {
    Outbox        outbox;
    const Message longest(MAX_MESSAGE_BYTES, 0x11);
    const Message tooLong(MAX_MESSAGE_BYTES + 1, 0x22);
    CHECK(!outbox.push(nullptr, 0));
    CHECK(!outbox.push(longest.data(), 0));
    CHECK(!outbox.push(nullptr, 4));
    CHECK(!outbox.push(tooLong.data(), tooLong.size()));
    CHECK(outbox.pending() == 0u);

    CHECK(outbox.push(longest.data(), longest.size()));
    for (uint32_t i = 1; i < Outbox::MOST_WAITING; ++i) {
        const Message message = numbered(i);
        REQUIRE(outbox.push(message.data(), message.size()));
    }
    const Message past = numbered(Outbox::MOST_WAITING);
    CHECK(!outbox.push(past.data(), past.size()));
    CHECK(outbox.pending() == Outbox::MOST_WAITING);

    // The longest message comes first, and the refused one never comes.
    Inbox                inbox;
    std::vector<Message> handed;
    for (size_t rounds = outbox.pending(); rounds > 0 && outbox.pending() > 0; --rounds) {
        for (Message& message : deliver(inbox, packetFrom(outbox))) handed.push_back(std::move(message));
        outbox.acknowledge(inbox.acknowledge());
    }
    REQUIRE(handed.size() == Outbox::MOST_WAITING);
    CHECK(handed.front() == longest);
    CHECK(handed.back() == numbered(Outbox::MOST_WAITING - 1));
    CHECK(outbox.pending() == 0u);
}

TEST("with MOST_WAITING messages waiting, an acknowledgement still confirms all of them or none") {
    const Message one = {1};
    // The second outbox's numbers wrap while its messages wait.
    for (const uint16_t confirmed : {uint16_t{0}, uint16_t{40000}}) {
        Outbox outbox;
        for (uint16_t sequence = 1; sequence <= confirmed; ++sequence) {
            REQUIRE(outbox.push(one.data(), one.size()));
            outbox.acknowledge(sequence);
        }
        uint16_t newest = confirmed;
        for (size_t i = 0; i < Outbox::MOST_WAITING; ++i) {
            REQUIRE(outbox.push(one.data(), one.size()));
            newest = sequenceAfter(newest);
        }
        outbox.acknowledge(confirmed);
        CHECK(outbox.pending() == Outbox::MOST_WAITING);
        outbox.acknowledge(newest);
        CHECK(outbox.pending() == 0u);
    }
}

TEST("a write with too little room writes only that no messages follow") {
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

    CHECK(deliver(inbox, packetFrom(outbox)) == std::vector<Message>{message});
}

TEST("a write takes the oldest messages that fit and stops at the first that does not") {
    Outbox two;
    Outbox three;
    // Each message is shorter than the one before, so the third would fit where the second does not.
    for (uint32_t i = 0; i < 3; ++i) {
        const Message message = messageOf(i, 7 - i);
        if (i < 2) REQUIRE(two.push(message.data(), message.size()));
        REQUIRE(three.push(message.data(), message.size()));
    }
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

TEST("an acknowledgement of zero drops no message, however far the numbers have got") {
    Outbox        outbox;
    const Message message = messageOf(1, 3);
    // Past half of the 16-bit space, a plain comparison would read zero as the newer.
    for (uint16_t sequence = 1; sequence <= 40000; ++sequence) {
        REQUIRE(outbox.push(message.data(), message.size()));
        outbox.acknowledge(sequence);
    }
    REQUIRE(outbox.push(message.data(), message.size()));
    outbox.acknowledge(0);
    CHECK(outbox.pending() == 1u);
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
