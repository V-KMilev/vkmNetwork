// Connection: sequencing, acknowledgement and timing between two ends, with no socket between them, and the little-endian numbers its header is made of.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "vkm_network/link.h"
#include "vkm_network/detail/connection.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/sequence.h"

#include "vkm_test/check.h"

namespace {

using Vkm::Network::Connection;
using Vkm::Network::MAX_SILENCE_PER_UPDATE;
using Vkm::Network::TIMEOUT_SECONDS;
using Vkm::Network::isNewerSequence;
using Vkm::Network::readLittleEndian;
using Vkm::Network::writeLittleEndian;

std::vector<uint8_t> packet(Connection& from) {
    std::vector<uint8_t> bytes(Connection::HEADER_BYTES);
    from.writeHeader(bytes.data());
    return bytes;
}

std::vector<uint16_t> take(Connection& to, const std::vector<uint8_t>& bytes, bool* took = nullptr) {
    std::vector<uint16_t> acknowledged;
    REQUIRE(bytes.size() == Connection::HEADER_BYTES);
    const bool accepted = to.accept(bytes.data(), acknowledged);
    if (took) *took = accepted;
    return acknowledged;
}

uint16_t sequenceOf(const std::vector<uint8_t>& bytes) {
    return static_cast<uint16_t>(bytes[0] | bytes[1] << 8);
}

} // namespace

TEST("a sequence is newer than the ones before it across the wrap, older than those after, and neither exactly half apart") {
    for (const uint32_t start : {0u, 1u, 100u, 32767u, 32768u, 65000u, 65535u}) {
        int wrong = 0;
        for (uint32_t ahead = 1; ahead < 0x8000; ahead += 97) {
            const uint16_t a = static_cast<uint16_t>(start);
            const uint16_t b = static_cast<uint16_t>(start + ahead);
            if (!isNewerSequence(b, a) || isNewerSequence(a, b)) ++wrong;
        }
        CHECK(wrong == 0);
        CHECK(!isNewerSequence(static_cast<uint16_t>(start), static_cast<uint16_t>(start)));
        // Exactly half apart, neither.
        CHECK(!isNewerSequence(static_cast<uint16_t>(start + 0x8000u), static_cast<uint16_t>(start)));
        CHECK(!isNewerSequence(static_cast<uint16_t>(start), static_cast<uint16_t>(start + 0x8000u)));
    }
    CHECK(isNewerSequence(0, 65535));
    CHECK(isNewerSequence(3, 65530));
    CHECK(!isNewerSequence(65530, 3));
}

TEST("no packet is numbered NO_SEQUENCE: the first is 1, and after 65535 comes 1") {
    Connection a;
    CHECK(a.nextSequence() == 1);
    uint16_t previous = 0;
    int zeros = 0;
    int wraps = 0;
    for (int i = 0; i < 70000; ++i) {
        const uint16_t sequence = sequenceOf(packet(a));
        if (sequence == Connection::NO_SEQUENCE) ++zeros;
        if (i == 0) CHECK(sequence == 1);
        if (previous == 65535) {
            ++wraps;
            CHECK(sequence == 1);
        }
        previous = sequence;
    }
    CHECK(zeros == 0);
    CHECK(wraps == 1);
}

TEST("a reply acknowledges the newest packet heard and the 32 before it, the one 32 back included") {
    Connection a;
    Connection b;
    for (int i = 0; i < 40; ++i) take(b, packet(a));

    std::vector<uint16_t> acknowledged = take(a, packet(b));
    std::sort(acknowledged.begin(), acknowledged.end());
    std::vector<uint16_t> expected;
    for (uint16_t sequence = 8; sequence <= 40; ++sequence) expected.push_back(sequence);
    CHECK(acknowledged == expected);
}

TEST("an accept empties the list it reports into first, so a list kept across peers holds one packet's") {
    Connection a;
    Connection b;
    take(b, packet(a));

    std::vector<uint16_t> acknowledged = {7, 8};
    const std::vector<uint8_t> reply   = packet(b);
    CHECK(a.accept(reply.data(), acknowledged));
    CHECK(acknowledged == std::vector<uint16_t>{1});

    // A refused one leaves it empty.
    CHECK(!a.accept(reply.data(), acknowledged));
    CHECK(acknowledged.empty());
}

TEST("a datagram refused as old reports nothing and times nothing, though no other acknowledged what it does") {
    Connection a;
    Connection b;
    // b's early reply acknowledges a's 1; its late one, after a's 41, no longer reaches back to it.
    take(b, packet(a));
    const std::vector<uint8_t> early = packet(b);
    for (int i = 0; i < 39; ++i) packet(a);
    take(b, packet(a));
    const std::vector<uint8_t> late = packet(b);

    a.advance(0.1f);
    CHECK(take(a, late) == std::vector<uint16_t>{41});
    const float trip = a.roundTrip();

    a.advance(0.1f);
    bool took = true;
    CHECK(take(a, early, &took).empty());
    CHECK(!took);
    CHECK(a.roundTrip() == trip);
}

TEST("each acknowledgement is reported once only") {
    Connection a;
    Connection b;
    for (int i = 0; i < 3; ++i) take(b, packet(a));

    CHECK(take(a, packet(b)).size() == 3u);
    CHECK(take(a, packet(b)).empty());

    take(b, packet(a));
    CHECK(take(a, packet(b)) == std::vector<uint16_t>{4});
}

TEST("a packet older than one already heard is refused, and refuse() takes back what the last accept heard") {
    Connection a;
    Connection b;
    const std::vector<uint8_t> first  = packet(a);
    const std::vector<uint8_t> second = packet(a);
    const std::vector<uint8_t> third  = packet(a);

    bool took = false;
    take(b, second, &took);
    CHECK(took);
    take(b, first, &took);
    CHECK(!took);
    take(b, second, &took);
    CHECK(!took);

    take(b, third, &took);
    CHECK(took);
    b.refuse();
    // The reply does not claim the third, and the third is taken when it comes again.
    std::vector<uint16_t> acknowledged = take(a, packet(b));
    std::sort(acknowledged.begin(), acknowledged.end());
    CHECK(acknowledged == std::vector<uint16_t>{2});
    take(b, third, &took);
    CHECK(took);
    CHECK(take(a, packet(b)) == std::vector<uint16_t>{3});
}

TEST("refusing after a refused accept takes back nothing, and a refused packet counts once, as missed") {
    Connection a;
    Connection b;
    const std::vector<uint8_t> first  = packet(a);
    const std::vector<uint8_t> second = packet(a);

    bool took = false;
    take(b, first, &took);
    take(b, second, &took);
    take(b, second, &took);
    CHECK(!took);
    b.refuse();
    take(b, second, &took);
    CHECK(!took);

    // Of 1 to 4 only 3 is refused: it is a gap the fourth steps over, and nothing else.
    take(b, packet(a));
    b.refuse();
    take(b, packet(a));
    CHECK_NEAR(b.lossFraction(), 1.0f / 4.0f, 1e-6f);
}

TEST("loss counts no gap at the wrap, where NO_SEQUENCE is skipped") {
    Connection a;
    Connection b;
    for (int i = 0; i < 70000; ++i) take(b, packet(a));
    CHECK(b.lossFraction() == 0.0f);
}

TEST("a packet lost a wrap ago times no packet sent since, and reports none twice") {
    Connection a;
    Connection b;
    packet(a);  // 1, lost
    std::vector<uint16_t> reported;
    for (int i = 0; i < 65545; ++i) {
        take(b, packet(a));
        a.advance(0.05f);
        const std::vector<uint16_t> acknowledged = take(a, packet(b));
        reported.insert(reported.end(), acknowledged.begin(), acknowledged.end());
    }
    CHECK_NEAR(a.roundTrip(), 0.05f, 1e-4f);
    CHECK(a.roundTripVariation() < 0.01f);
    // Each packet taken is reported once, in turn: 2 to 65535, then 1 to 11 after the wrap.
    std::vector<uint16_t> expected;
    for (uint32_t sequence = 2; sequence <= 65535; ++sequence) {
        expected.push_back(static_cast<uint16_t>(sequence));
    }
    for (uint16_t sequence = 1; sequence <= 11; ++sequence) expected.push_back(sequence);
    CHECK(reported.size() == expected.size());
    CHECK(std::equal(reported.begin(), reported.end(), expected.begin(), expected.end()));
}

TEST("a packet numbered NO_SEQUENCE is refused, and one acknowledging it reports nothing") {
    Connection b;
    bool took = true;
    take(b, std::vector<uint8_t>(Connection::HEADER_BYTES, 0), &took);
    CHECK(!took);

    // Sequence 1, acknowledging 5 and, five before it, NO_SEQUENCE, which b never sent.
    const std::vector<uint8_t> header = {0x01, 0x00, 0x05, 0x00, 0x10, 0x00, 0x00, 0x00};
    CHECK(take(b, header, &took).empty());
    CHECK(took);
    CHECK(b.roundTrip() == 0.0f);
}

TEST("a reply after a packet 32 past the newest heard acknowledges both, and after one 33 past only that one") {
    Connection a;
    Connection b;
    for (int i = 0; i < 70; ++i) {
        const std::vector<uint8_t> bytes = packet(a);
        const uint16_t sequence = sequenceOf(bytes);
        if (sequence == 1 || sequence == 33 || sequence == 66) take(b, bytes);
    }
    std::vector<uint16_t> acknowledged = take(a, packet(b));
    std::sort(acknowledged.begin(), acknowledged.end());
    CHECK(acknowledged == std::vector<uint16_t>{66});

    Connection c;
    Connection d;
    for (int i = 0; i < 33; ++i) {
        const std::vector<uint8_t> bytes = packet(c);
        if (sequenceOf(bytes) == 1 || sequenceOf(bytes) == 33) take(d, bytes);
    }
    acknowledged = take(c, packet(d));
    std::sort(acknowledged.begin(), acknowledged.end());
    CHECK(acknowledged == (std::vector<uint16_t>{1, 33}));
}

TEST("a packet is remembered while 254 more go out and not past them, across the wrap too") {
    // Whether a reply to the packet numbered first, after more go out unheard, still reports it.
    const auto reported = [](uint16_t first, int more) {
        Connection a;
        Connection b;
        while (a.nextSequence() != first) packet(a);
        take(b, packet(a));
        for (int i = 0; i < more; ++i) packet(a);
        return take(a, packet(b)) == std::vector<uint16_t>{first};
    };
    for (const uint16_t first : {uint16_t{1000}, uint16_t{65280}, uint16_t{65281}, uint16_t{65535}}) {
        CHECK(reported(first, 254));
        CHECK(!reported(first, 255));
    }
}

TEST("an end that has heard nothing acknowledges nothing") {
    Connection a;
    Connection b;
    for (int i = 0; i < 3; ++i) packet(a);

    const std::vector<uint8_t> first = packet(b);
    const auto headerEnd = first.begin() + Connection::HEADER_BYTES;
    CHECK(std::all_of(first.begin() + 2, headerEnd, [](uint8_t v) { return v == 0; }));
    bool took = false;
    CHECK(take(a, first, &took).empty());
    CHECK(took);
    CHECK(a.roundTrip() == 0.0f);
}

TEST("a header that says it has heard nothing acknowledges nothing, whatever its bits say") {
    Connection a;
    // a's last 32 packets went out as 65504 to 65535, the 32 before NO_SEQUENCE.
    for (int i = 0; i < 65535; ++i) packet(a);
    REQUIRE(a.nextSequence() == 1);

    const std::vector<uint8_t> header = {0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};
    bool took = false;
    CHECK(take(a, header, &took).empty());
    CHECK(took);
}

TEST("the round trip settles on a steady trip and moves a tenth of the way to a new one each trip, and loss counts the gaps heard") {
    Connection a;
    Connection b;

    const auto trip = [&](float seconds) {
        take(b, packet(a));
        a.advance(seconds);
        take(a, packet(b));
    };
    for (int i = 0; i < 50; ++i) trip(0.1f);
    CHECK_NEAR(a.roundTrip(), 0.1f, 1e-5f);
    CHECK_NEAR(a.roundTripVariation(), 0.0f, 1e-5f);

    trip(0.3f);
    CHECK_NEAR(a.roundTrip(), 0.12f, 1e-4f);
    CHECK_NEAR(a.roundTripVariation(), 0.02f, 1e-4f);
    for (int i = 0; i < 200; ++i) trip(0.3f);
    CHECK_NEAR(a.roundTrip(), 0.3f, 1e-3f);
    CHECK(a.roundTripVariation() < 0.01f);

    // A shorter trip varies it as much as a longer one.
    trip(0.1f);
    CHECK_NEAR(a.roundTrip(), 0.28f, 1e-3f);
    CHECK_NEAR(a.roundTripVariation(), 0.02f, 1e-3f);

    // Packets 2, 4 and 7 of eight arrive: counted from the first taken, three missed of six.
    Connection c;
    Connection d;
    CHECK(d.lossFraction() == 0.0f);
    for (int sequence = 1; sequence <= 8; ++sequence) {
        const std::vector<uint8_t> bytes = packet(c);
        if (sequence == 2 || sequence == 4 || sequence == 7) take(d, bytes);
    }
    CHECK_NEAR(d.lossFraction(), 3.0f / 6.0f, 1e-6f);

    // A gap wider than the 32 a header remembers is counted whole: 8 to 48 lost, 49 taken.
    for (int sequence = 9; sequence <= 48; ++sequence) packet(c);
    take(d, packet(c));
    CHECK_NEAR(d.lossFraction(), 44.0f / 48.0f, 1e-6f);
}

TEST("an end that sends twice as often as its peer reads the link's round trip, not the wait for its peer's next packet") {
    Connection a;
    Connection b;

    // 50 ms each way, in 10 ms frames; a frame reads what has arrived, then sends: a every frame, b every other one.
    constexpr int   DELAY = 5;
    constexpr float FRAME = 0.01f;
    struct InFlight {
        int                  due = 0;
        std::vector<uint8_t> bytes;
    };
    std::vector<InFlight> toA;
    std::vector<InFlight> toB;
    const auto arrive = [](std::vector<InFlight>& link, Connection& to, int frame) {
        while (!link.empty() && link.front().due <= frame) {
            take(to, link.front().bytes);
            link.erase(link.begin());
        }
    };
    for (int frame = 0; frame < 400; ++frame) {
        arrive(toA, a, frame);
        arrive(toB, b, frame);
        toB.push_back({frame + DELAY, packet(a)});
        if (frame % 2 == 0) toA.push_back({frame + DELAY, packet(b)});
        a.advance(FRAME);
        b.advance(FRAME);
    }

    // Each of b's replies newly acknowledges two of a's: the newest, sent the round trip before it arrives, and one that waited a frame at b.
    CHECK_NEAR(a.roundTrip(), 2 * DELAY * FRAME, 1e-4f);
    CHECK_NEAR(a.roundTripVariation(), 0.0f, 1e-4f);
    CHECK_NEAR(b.roundTrip(), 2 * DELAY * FRAME, 1e-4f);
}

TEST("one advance adds at most MAX_SILENCE_PER_UPDATE of silence, which times out past TIMEOUT_SECONDS, and a packet ends it") {
    Connection a;
    Connection b;
    // As many as reach TIMEOUT_SECONDS exactly, the first a long stall.
    const int updates = static_cast<int>(TIMEOUT_SECONDS / MAX_SILENCE_PER_UPDATE);
    REQUIRE(static_cast<float>(updates) * MAX_SILENCE_PER_UPDATE == TIMEOUT_SECONDS);
    b.advance(60.0f);
    CHECK(!b.timedOut(TIMEOUT_SECONDS));

    for (int i = 1; i < updates; ++i) b.advance(MAX_SILENCE_PER_UPDATE);
    CHECK(!b.timedOut(TIMEOUT_SECONDS));
    b.advance(0.01f);
    CHECK(b.timedOut(TIMEOUT_SECONDS));
    CHECK(!b.timedOut(2 * TIMEOUT_SECONDS));

    take(b, packet(a));
    CHECK(!b.timedOut(TIMEOUT_SECONDS));

    // One taken and then refused for its payload ended it too: its sender is alive.
    for (int i = 0; i <= updates; ++i) b.advance(MAX_SILENCE_PER_UPDATE);
    REQUIRE(b.timedOut(TIMEOUT_SECONDS));
    take(b, packet(a));
    b.refuse();
    CHECK(!b.timedOut(TIMEOUT_SECONDS));
}

TEST("silence is counted to the frame for a week: a time-out of a day, or of a week, passes within a frame of it at 60 updates a second") {
    const float frame = 1.0f / 60.0f;
    for (const float timeout : {86400.0f, 604800.0f}) {
        // The first update past it, as each frame's float adds up exactly.
        const int64_t past = static_cast<int64_t>(std::floor(static_cast<double>(timeout) / frame)) + 1;
        Connection silent;
        int64_t updates = 0;
        while (!silent.timedOut(timeout) && updates <= past + 1) {
            silent.advance(frame);
            ++updates;
        }
        CHECK(updates >= past - 1);
        CHECK(updates <= past + 1);
    }
}

TEST("a datagram the connection refuses does not end the silence: an old one, a copy, one numbered NO_SEQUENCE") {
    Connection a;
    Connection b;
    const std::vector<uint8_t> first  = packet(a);
    const std::vector<uint8_t> second = packet(a);
    take(b, second);
    // To TIMEOUT_SECONDS exactly.
    const int updates = static_cast<int>(TIMEOUT_SECONDS / MAX_SILENCE_PER_UPDATE);
    REQUIRE(static_cast<float>(updates) * MAX_SILENCE_PER_UPDATE == TIMEOUT_SECONDS);
    for (int i = 0; i < updates; ++i) b.advance(MAX_SILENCE_PER_UPDATE);
    CHECK(!b.timedOut(TIMEOUT_SECONDS));

    bool took = true;
    take(b, first, &took);
    CHECK(!took);
    take(b, second, &took);
    CHECK(!took);
    take(b, std::vector<uint8_t>(Connection::HEADER_BYTES, 0), &took);
    CHECK(!took);
    b.advance(0.01f);
    CHECK(b.timedOut(TIMEOUT_SECONDS));
}

TEST("a header's bytes are the same on every machine: each number little-endian") {
    Connection a;
    Connection b;
    // a's next sequence is 0x0102; it has heard b's 0x012B and 0x012C.
    for (int i = 1; i < 0x0102; ++i) packet(a);
    for (int i = 1; i < 0x012B; ++i) packet(b);
    take(a, packet(b));
    take(a, packet(b));

    CHECK(packet(a) == std::vector<uint8_t>{0x02, 0x01, 0x2C, 0x01, 0x01, 0x00, 0x00, 0x00});
    CHECK(packet(a) == std::vector<uint8_t>{0x03, 0x01, 0x2C, 0x01, 0x01, 0x00, 0x00, 0x00});
}

TEST("a little-endian number takes its type's bytes and no more: a write leaves the byte after it, a read stops short of it") {
    const auto written = [](auto value) {
        std::vector<uint8_t> bytes(sizeof(value) + 1, 0xAA);
        writeLittleEndian(bytes.data(), value);
        return bytes;
    };
    CHECK(written(uint16_t{0x0102}) == std::vector<uint8_t>{0x02, 0x01, 0xAA});
    CHECK(written(uint32_t{0x01020304u}) == std::vector<uint8_t>{0x04, 0x03, 0x02, 0x01, 0xAA});
    CHECK(written(uint64_t{0x0102030405060708u}) == std::vector<uint8_t>{8, 7, 6, 5, 4, 3, 2, 1, 0xAA});

    // Each read from a buffer as long as its number, so one past it is out of bounds.
    const std::vector<uint8_t> two   = {0x02, 0x01};
    const std::vector<uint8_t> four  = {0x04, 0x03, 0x02, 0x01};
    const std::vector<uint8_t> eight = {8, 7, 6, 5, 4, 3, 2, 1};
    CHECK(readLittleEndian<uint16_t>(two.data()) == 0x0102u);
    CHECK(readLittleEndian<uint32_t>(four.data()) == 0x01020304u);
    CHECK(readLittleEndian<uint64_t>(eight.data()) == 0x0102030405060708u);
}
