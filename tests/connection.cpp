// Connection between two ends with no socket between them, and the little-endian numbers in its header.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "vkm_network/link.h"
#include "vkm_network/detail/connection.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/sequence.h"

#include "vkm_test/check.h"
#include "vkm_test/scratch.h"

namespace {

using Vkm::Network::Connection;
using Vkm::Network::KEEPALIVE_SECONDS;
using Vkm::Network::MOST_AHEAD;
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

TEST("a sequence number is newer than those before it, also where the numbers wrap") {
    for (const uint32_t start : {0u, 1u, 100u, 32767u, 32768u, 65000u, 65535u}) {
        int wrong = 0;
        for (uint32_t ahead = 1; ahead < 0x8000; ahead += 97) {
            const uint16_t a = static_cast<uint16_t>(start);
            const uint16_t b = static_cast<uint16_t>(start + ahead);
            if (!isNewerSequence(b, a) || isNewerSequence(a, b)) ++wrong;
        }
        CHECK(wrong == 0);
        CHECK(!isNewerSequence(static_cast<uint16_t>(start), static_cast<uint16_t>(start)));
        // At exactly half the space apart, neither is newer.
        CHECK(!isNewerSequence(static_cast<uint16_t>(start + 0x8000u), static_cast<uint16_t>(start)));
        CHECK(!isNewerSequence(static_cast<uint16_t>(start), static_cast<uint16_t>(start + 0x8000u)));
    }
    CHECK(isNewerSequence(0, 65535));
    CHECK(isNewerSequence(3, 65530));
    CHECK(!isNewerSequence(65530, 3));
}

TEST("the first packet is number 1, and so is the one after 65535") {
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

TEST("a reply acknowledges the newest packet and the 32 before it") {
    Connection a;
    Connection b;
    for (int i = 0; i < 40; ++i) take(b, packet(a));

    std::vector<uint16_t> acknowledged = take(a, packet(b));
    std::sort(acknowledged.begin(), acknowledged.end());
    std::vector<uint16_t> expected;
    for (uint16_t sequence = 8; sequence <= 40; ++sequence) expected.push_back(sequence);
    CHECK(acknowledged == expected);
}

TEST("accept() empties the list of acknowledgements before it fills it") {
    Connection a;
    Connection b;
    take(b, packet(a));

    std::vector<uint16_t> acknowledged = {7, 8};
    const std::vector<uint8_t> reply   = packet(b);
    CHECK(a.accept(reply.data(), acknowledged));
    CHECK(acknowledged == std::vector<uint16_t>{1});

    CHECK(!a.accept(reply.data(), acknowledged));
    CHECK(acknowledged.empty());
}

TEST("a packet refused as old reports no acknowledgement and times no round trip") {
    Connection a;
    Connection b;
    // b's early reply acknowledges a's packet 1. Its late one comes after a's packet 41, and no longer reaches back to packet 1.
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

TEST("an acknowledgement is reported only once") {
    Connection a;
    Connection b;
    for (int i = 0; i < 3; ++i) take(b, packet(a));

    CHECK(take(a, packet(b)).size() == 3u);
    CHECK(take(a, packet(b)).empty());

    take(b, packet(a));
    CHECK(take(a, packet(b)) == std::vector<uint16_t>{4});
}

TEST("an old packet is refused, and refuse() takes back the one that was just accepted") {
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
    // The reply does not claim the third packet, so the third is taken when it comes again.
    std::vector<uint16_t> acknowledged = take(a, packet(b));
    std::sort(acknowledged.begin(), acknowledged.end());
    CHECK(acknowledged == std::vector<uint16_t>{2});
    take(b, third, &took);
    CHECK(took);
    CHECK(take(a, packet(b)) == std::vector<uint16_t>{3});
}

TEST("refuse() undoes only an accepted packet, which then counts as lost once") {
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

    // Of packets 1 to 4 only 3 is refused, which the fourth counts as a gap.
    take(b, packet(a));
    b.refuse();
    take(b, packet(a));
    CHECK(b.packetsMissed() == 1u);
    CHECK(b.packetsTaken() == 3u);
}

TEST("no packet counts as lost where the numbers wrap") {
    Connection a;
    Connection b;
    for (int i = 0; i < 70000; ++i) take(b, packet(a));
    CHECK(b.packetsMissed() == 0u);
    CHECK(b.packetsTaken() == 70000u);
}

TEST("a lost packet does not disturb the one that gets its number after the wrap") {
    Connection a;
    Connection b;
    packet(a);  // lost
    std::vector<uint16_t> reported;
    for (int i = 0; i < 65545; ++i) {
        take(b, packet(a));
        a.advance(0.05f);
        const std::vector<uint16_t> acknowledged = take(a, packet(b));
        reported.insert(reported.end(), acknowledged.begin(), acknowledged.end());
    }
    CHECK_NEAR(a.roundTrip(), 0.05f, 1e-4f);
    CHECK(a.roundTripVariation() < 0.01f);
    // 2 to 65535, then 1 to 11 after the wrap.
    std::vector<uint16_t> expected;
    for (uint32_t sequence = 2; sequence <= 65535; ++sequence) {
        expected.push_back(static_cast<uint16_t>(sequence));
    }
    for (uint16_t sequence = 1; sequence <= 11; ++sequence) expected.push_back(sequence);
    CHECK(reported.size() == expected.size());
    CHECK(std::equal(reported.begin(), reported.end(), expected.begin(), expected.end()));
}

TEST("a packet with the number NO_SEQUENCE is refused, and acknowledging that number reports nothing") {
    Connection b;
    bool took = true;
    take(b, std::vector<uint8_t>(Connection::HEADER_BYTES, 0), &took);
    CHECK(!took);

    // Sequence 1. It acknowledges packet 5 and, through its bits, the number five before it, which is NO_SEQUENCE.
    const std::vector<uint8_t> header = {0x01, 0x00, 0x05, 0x00, 0x10, 0x00, 0x00, 0x00};
    CHECK(take(b, header, &took).empty());
    CHECK(took);
    CHECK(b.roundTrip() == 0.0f);
}

TEST("a reply acknowledges a packet 32 before the newest but not one 33 before it") {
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

TEST("a packet can still be acknowledged after MOST_AHEAD / 2 - 1 more were sent but not after MOST_AHEAD") {
    // Whether a reply to the packet numbered first still reports it, after more packets that the peer never heard.
    const auto reported = [](uint16_t first, int more) {
        Connection a;
        Connection b;
        while (a.nextSequence() != first) packet(a);
        take(b, packet(a));
        for (int i = 0; i < more; ++i) packet(a);
        return take(a, packet(b)) == std::vector<uint16_t>{first};
    };
    for (const uint16_t first : {uint16_t{1}, uint16_t{1000}, uint16_t{49153}, uint16_t{65535}}) {
        CHECK(reported(first, MOST_AHEAD / 2 - 1));
        CHECK(!reported(first, MOST_AHEAD));
    }
}

TEST("a packet that is acknowledged seconds later is reported and timed") {
    Connection a;
    Connection b;
    take(b, packet(a));
    for (int i = 0; i < 4 * 128; ++i) {
        a.advance(1.0f / 128.0f);
        packet(a);
    }
    CHECK(take(a, packet(b)) == std::vector<uint16_t>{1});
    CHECK(a.roundTrip() == 4.0f);
}

TEST("with many packets in flight, each is confirmed once and nothing allocates once the list of sent packets has its room") {
    // Each way, so a packet is confirmed 2 * IN_FLIGHT sends after it went.
    constexpr size_t IN_FLIGHT = 200;
    Connection a;
    Connection b;
    std::vector<std::array<uint8_t, Connection::HEADER_BYTES>> up(IN_FLIGHT);
    std::vector<std::array<uint8_t, Connection::HEADER_BYTES>> down(IN_FLIGHT);
    std::vector<uint16_t> acknowledged;
    acknowledged.reserve(64);
    uint64_t allocated = 0;
    size_t   confirmed = 0;
    for (size_t i = 0; i < 20 * IN_FLIGHT; ++i) {
        if (i == 10 * IN_FLIGHT) {
            allocated = Vkm::Test::allocations();
            confirmed = 0;
        }
        std::array<uint8_t, Connection::HEADER_BYTES>& fromA = up[i % IN_FLIGHT];
        std::array<uint8_t, Connection::HEADER_BYTES>& fromB = down[i % IN_FLIGHT];
        if (i >= IN_FLIGHT) {
            REQUIRE(b.accept(fromA.data(), acknowledged));
            confirmed += acknowledged.size();
            REQUIRE(a.accept(fromB.data(), acknowledged));
            confirmed += acknowledged.size();
        }
        a.writeHeader(fromA.data());
        b.writeHeader(fromB.data());
    }
    CHECK(Vkm::Test::allocations() - allocated == 0u);
    CHECK(confirmed == 2 * 10 * IN_FLIGHT);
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
    // a's last 32 packets are 65504 to 65535, the 32 before NO_SEQUENCE.
    for (int i = 0; i < 65535; ++i) packet(a);
    REQUIRE(a.nextSequence() == 1);

    const std::vector<uint8_t> header = {0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};
    bool took = false;
    CHECK(take(a, header, &took).empty());
    CHECK(took);
}

TEST("a trip moves the smoothed one an eighth of the way, and its error moves the variation a quarter") {
    Connection a;
    Connection b;

    // One trip is measured in each, so each counts in full.
    const auto trip = [&](float seconds) {
        take(b, packet(a));
        a.advance(seconds);
        take(a, packet(b));
    };
    trip(0.1f);
    CHECK_NEAR(a.roundTrip(), 0.1f, 1e-6f);
    CHECK_NEAR(a.roundTripVariation(), 0.05f, 1e-6f);
    for (int i = 0; i < 50; ++i) trip(0.1f);
    CHECK_NEAR(a.roundTrip(), 0.1f, 1e-5f);
    CHECK_NEAR(a.roundTripVariation(), 0.0f, 1e-5f);

    trip(0.3f);
    CHECK_NEAR(a.roundTrip(), 0.125f, 1e-4f);
    CHECK_NEAR(a.roundTripVariation(), 0.05f, 1e-4f);
    for (int i = 0; i < 200; ++i) trip(0.3f);
    CHECK_NEAR(a.roundTrip(), 0.3f, 1e-3f);
    CHECK(a.roundTripVariation() < 0.01f);

    // A shorter trip changes the variation as a longer one does. It comes its own trip after the last, so it counts in full.
    trip(0.1f);
    CHECK_NEAR(a.roundTrip(), 0.3f - 0.2f / 8.0f, 1e-3f);
    CHECK_NEAR(a.roundTripVariation(), 0.2f / 4.0f, 1e-3f);

    // So does a trip of no time.
    const float before = a.roundTrip();
    a.advance(0.1f);
    trip(0.0f);
    CHECK_NEAR(a.roundTrip(), before * 7.0f / 8.0f, 1e-6f);
}

TEST("a variation that dies away becomes zero, and no subnormal float") {
    Connection a;
    Connection b;
    // Enough trips for the variation, half a trip at first and a quarter less at each, to pass the smallest normal float.
    for (int i = 0; i < 400; ++i) {
        take(b, packet(a));
        a.advance(0.1f);
        take(a, packet(b));
    }
    CHECK_NEAR(a.roundTrip(), 0.1f, 1e-6f);
    CHECK(a.roundTripVariation() == 0.0f);
}

TEST("the smoothed round trip follows the time, not how many packets measure it") {
    // A packet goes out every that many ticks of 1/1024 second, and its reply comes after a trip that grows from an eighth of a second to three. The smoothed trip is read a second after the first long one.
    const auto smoothed = [](int every) {
        constexpr int SHORT = 128;
        constexpr int LONG  = 384;
        constexpr int GROWS = 2048;
        struct Reply {
            int                  due = 0;
            std::vector<uint8_t> bytes;
        };
        Connection         a;
        Connection         b;
        std::vector<Reply> replies;
        size_t             next = 0;
        for (int tick = 0; tick <= GROWS + LONG + 1024; ++tick) {
            if (tick % every == 0) {
                take(b, packet(a));
                replies.push_back({tick + (tick < GROWS ? SHORT : LONG), packet(b)});
            }
            for (; next < replies.size() && replies[next].due <= tick; ++next) take(a, replies[next].bytes);
            a.advance(1.0f / 1024.0f);
        }
        return a.roundTrip();
    };
    // 16 and 128 packets a second.
    const float seldom = smoothed(64);
    const float often  = smoothed(8);
    CHECK_NEAR(seldom, often, 0.005f);
    CHECK(often > 0.2f);
    CHECK(often < 0.3f);
}

TEST("after a stall, the short trips bring the smoothed round trip down as fast as they come, however long the stall was") {
    // 64 packets a second in ticks of 1/1024 second, each answered an eighth of a second later. The replies due in a stall all come at its end, and the first of them times a trip as long as the stall.
    constexpr int   PER_SECOND = 1024;
    constexpr int   EVERY      = 16;
    constexpr int   TRIP       = 128;
    constexpr float TICK       = 1.0f / PER_SECOND;
    constexpr float trip       = TRIP * TICK;
    constexpr float tenth      = trip / 10.0f;
    struct Reply {
        int                  due = 0;
        std::vector<uint8_t> bytes;
    };
    struct Back {
        double taken   = std::numeric_limits<double>::infinity();  ///< Seconds from the stall's end until the smoothed trip is within a tenth of the trip, if it is by the time allowed.
        double allowed = 0.0;  ///< An eighth of the error in each trip's time, so e in eight trips, to the reply after.
    };
    const auto stall = [&](int seconds) {
        const int  start = 4 * PER_SECOND;
        const int  end   = start + seconds * PER_SECOND;
        Connection a;
        Connection b;
        std::vector<Reply> replies;
        size_t             next = 0;
        Back               back;
        for (int tick = 0; (tick - end) * TICK <= back.allowed; ++tick) {
            if (tick % EVERY == 0) {
                take(b, packet(a));
                const int due = tick + TRIP;
                replies.push_back({due >= start && due < end ? end : due, packet(b)});
            }
            for (; next < replies.size() && replies[next].due <= tick; ++next) take(a, replies[next].bytes);
            if (tick == end) {
                const float error = a.roundTrip() - trip;
                REQUIRE(error > tenth);
                back.allowed = 8.0 * trip * std::log(error / tenth) + EVERY * TICK;
            }
            if (tick >= end && a.roundTrip() - trip <= tenth) {
                back.taken = (tick - end) * TICK;
                break;
            }
            a.advance(TICK);
        }
        return back;
    };
    for (const int seconds : {2, 10, 60}) {
        const Back back = stall(seconds);
        CHECK(back.taken <= back.allowed);
    }
}

TEST("the packets missed are those skipped since the first one taken") {
    // Packets 2, 4 and 7 of eight arrive, so three of the six from 2 to 7 were missed.
    Connection c;
    Connection d;
    CHECK(d.packetsMissed() == 0u);
    CHECK(d.packetsTaken() == 0u);
    for (int sequence = 1; sequence <= 8; ++sequence) {
        const std::vector<uint8_t> bytes = packet(c);
        if (sequence == 2 || sequence == 4 || sequence == 7) take(d, bytes);
    }
    CHECK(d.packetsMissed() == 3u);
    CHECK(d.packetsTaken() == 3u);

    // Wider than the 32 packets a header remembers: 8 to 48 are lost and 49 is taken.
    for (int sequence = 9; sequence <= 48; ++sequence) packet(c);
    take(d, packet(c));
    CHECK(d.packetsMissed() == 44u);
    CHECK(d.packetsTaken() == 4u);
}

TEST("the round trip leaves out the time that a packet waits for the peer's next send") {
    Connection a;
    Connection b;

    // A packet takes five frames each way. A frame first reads what has arrived and then sends, a in every frame and b in every other.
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

    // Each of b's replies acknowledges two more of a's packets. The older one waited a frame at b.
    CHECK_NEAR(a.roundTrip(), 2 * DELAY * FRAME, 1e-4f);
    CHECK_NEAR(a.roundTripVariation(), 0.0f, 1e-4f);
    CHECK_NEAR(b.roundTrip(), 2 * DELAY * FRAME, 1e-4f);
}

TEST("one update adds at most KEEPALIVE_SECONDS of silence, and a packet ends it") {
    Connection a;
    Connection b;
    // This many updates reach TIMEOUT_SECONDS exactly. The first is a long stall.
    const int updates = static_cast<int>(TIMEOUT_SECONDS / KEEPALIVE_SECONDS);
    REQUIRE(static_cast<float>(updates) * KEEPALIVE_SECONDS == TIMEOUT_SECONDS);
    b.advance(60.0f);
    CHECK(!b.timedOut(TIMEOUT_SECONDS));

    for (int i = 1; i < updates; ++i) b.advance(KEEPALIVE_SECONDS);
    CHECK(!b.timedOut(TIMEOUT_SECONDS));
    b.advance(0.01f);
    CHECK(b.timedOut(TIMEOUT_SECONDS));
    CHECK(!b.timedOut(2 * TIMEOUT_SECONDS));

    take(b, packet(a));
    CHECK(!b.timedOut(TIMEOUT_SECONDS));

    // A refused payload also ends the silence, because its sender is alive.
    for (int i = 0; i <= updates; ++i) b.advance(KEEPALIVE_SECONDS);
    REQUIRE(b.timedOut(TIMEOUT_SECONDS));
    take(b, packet(a));
    b.refuse();
    CHECK(!b.timedOut(TIMEOUT_SECONDS));
}

TEST("a time-out of a day or a week passes within a frame of its time") {
    const float frame = 1.0f / 60.0f;
    for (const float timeout : {86400.0f, 604800.0f}) {
        // The first update past the time-out, if the seconds add up exactly.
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

TEST("a packet that the connection refuses does not end the silence") {
    Connection a;
    Connection b;
    const std::vector<uint8_t> first  = packet(a);
    const std::vector<uint8_t> second = packet(a);
    take(b, second);
    // This many updates reach TIMEOUT_SECONDS exactly.
    const int updates = static_cast<int>(TIMEOUT_SECONDS / KEEPALIVE_SECONDS);
    REQUIRE(static_cast<float>(updates) * KEEPALIVE_SECONDS == TIMEOUT_SECONDS);
    for (int i = 0; i < updates; ++i) b.advance(KEEPALIVE_SECONDS);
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

TEST("the numbers in a header are little-endian") {
    Connection a;
    Connection b;
    // a's next sequence is 0x0102, and it has heard b's 0x012B and 0x012C.
    for (int i = 1; i < 0x0102; ++i) packet(a);
    for (int i = 1; i < 0x012B; ++i) packet(b);
    take(a, packet(b));
    take(a, packet(b));

    CHECK(packet(a) == std::vector<uint8_t>{0x02, 0x01, 0x2C, 0x01, 0x01, 0x00, 0x00, 0x00});
    CHECK(packet(a) == std::vector<uint8_t>{0x03, 0x01, 0x2C, 0x01, 0x01, 0x00, 0x00, 0x00});
}

TEST("a little-endian number is read and written without touching the byte after it") {
    const auto written = [](auto value) {
        std::vector<uint8_t> bytes(sizeof(value) + 1, 0xAA);
        writeLittleEndian(bytes.data(), value);
        return bytes;
    };
    CHECK(written(uint16_t{0x0102}) == std::vector<uint8_t>{0x02, 0x01, 0xAA});
    CHECK(written(uint32_t{0x01020304u}) == std::vector<uint8_t>{0x04, 0x03, 0x02, 0x01, 0xAA});
    CHECK(written(uint64_t{0x0102030405060708u}) == std::vector<uint8_t>{8, 7, 6, 5, 4, 3, 2, 1, 0xAA});

    // Each buffer has exactly the number's size, so a read of one byte more is out of bounds.
    const std::vector<uint8_t> two   = {0x02, 0x01};
    const std::vector<uint8_t> four  = {0x04, 0x03, 0x02, 0x01};
    const std::vector<uint8_t> eight = {8, 7, 6, 5, 4, 3, 2, 1};
    CHECK(readLittleEndian<uint16_t>(two.data()) == 0x0102u);
    CHECK(readLittleEndian<uint32_t>(four.data()) == 0x01020304u);
    CHECK(readLittleEndian<uint64_t>(eight.data()) == 0x0102030405060708u);
}
