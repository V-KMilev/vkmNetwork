// Connection between two ends with no socket between them, and the little-endian numbers in its header.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "vkm_network/detail/connection.h"

#include "vkm_test/check.h"

namespace {

using Vkm::Network::Connection;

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

TEST("where the numbers wrap, no packet counts as lost or as one from before") {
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
    CHECK(reported == expected);
    // What was lost before the first packet that came is not known to be missed.
    CHECK(b.packetsMissed() == 0u);
    CHECK(b.packetsTaken() == 65545u);
}

TEST("the number NO_SEQUENCE is neither taken as a packet nor acknowledged") {
    Connection fresh;
    // An end that has heard nothing says so with that number.
    CHECK(packet(fresh) == (std::vector<uint8_t>{0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
    struct Row {
        const char*           name;
        int                   sent;  ///< How many packets the end sent before the header comes.
        std::vector<uint8_t>  header;
        std::vector<uint16_t> acknowledged;
    };
    const Row rows[] = {
        {"nothing is heard",                                    3,     {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {}},
        {"nothing is heard, but the bits name the 32 before 0", 65535, {0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF}, {}},
        {"packet 5 is heard, and the bits name 0",              65540, {0x01, 0x00, 0x05, 0x00, 0x10, 0x00, 0x00, 0x00}, {5}},
    };
    for (const Row& row : rows) {
        std::printf("  %s\n", row.name);
        Connection a;
        for (int i = 0; i < row.sent; ++i) packet(a);
        bool took = true;
        take(a, std::vector<uint8_t>(Connection::HEADER_BYTES, 0), &took);
        CHECK(!took);
        CHECK(take(a, row.header, &took) == row.acknowledged);
        CHECK(took);
    }
}

TEST("a reply acknowledges the packets that came, back to 32 before the newest") {
    struct Row {
        int                   sent;
        std::vector<uint16_t> lost;
        std::vector<uint16_t> acknowledged;
    };
    // Every number from first to last.
    const auto range = [](uint16_t first, uint16_t last) {
        std::vector<uint16_t> numbers;
        for (uint16_t number = first; number <= last; ++number) numbers.push_back(number);
        return numbers;
    };
    const Row rows[] = {
        {40, {},            range(8, 40)},
        {33, range(2, 32),  {1, 33}},
        {34, range(2, 33),  {34}},
    };
    for (const Row& row : rows) {
        std::printf("  %d sent\n", row.sent);
        Connection a;
        Connection b;
        for (int i = 0; i < row.sent; ++i) {
            const std::vector<uint8_t> bytes = packet(a);
            if (std::count(row.lost.begin(), row.lost.end(), sequenceOf(bytes)) == 0) take(b, bytes);
        }
        std::vector<uint16_t> acknowledged = take(a, packet(b));
        std::sort(acknowledged.begin(), acknowledged.end());
        CHECK(acknowledged == row.acknowledged);
    }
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
