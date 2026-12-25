// BitWriter and BitReader.

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "vkm_network/bit_stream.h"

#include "vkm_test/check.h"

namespace {

using Vkm::Network::BitReader;
using Vkm::Network::BitWriter;

uint32_t rawOf(float value) {
    uint32_t raw = 0;
    std::memcpy(&raw, &value, sizeof(raw));
    return raw;
}

float floatOf(uint32_t raw) {
    float value = 0.0f;
    std::memcpy(&value, &raw, sizeof(value));
    return value;
}

} // namespace

TEST("a value of any width from 0 to 32 bits reads back as it was written, at any bit offset") {
    int wrong = 0;
    std::string first;
    for (uint32_t offset = 0; offset < 8; ++offset) {
        for (uint32_t width = 0; width <= 32; ++width) {
            for (const uint32_t pattern : {0xFFFFFFFFu, 0xA5A5A5A5u, 0x5A5A5A5Au, 0x80000001u, 0u}) {
                const uint32_t value = width == 32 ? pattern : pattern & ((1u << width) - 1u);

                std::vector<uint8_t> bytes;
                BitWriter            out(bytes, 16);
                out.writeBits(0x55u, offset);
                out.writeBits(pattern, width);
                out.writeBits(0x2u, 2);

                BitReader in(bytes.data(), bytes.size());
                const uint32_t before = in.readBits(offset);
                const uint32_t read   = in.readBits(width);
                const uint32_t marker = in.readBits(2);
                const bool right = before == (0x55u & ((1u << offset) - 1u)) && read == value
                    && marker == 0x2u && !in.failed() && !out.overflowed()
                    && out.bitCount() == offset + width + 2 && bytes.size() == (offset + width + 2 + 7) / 8;
                if (!right && wrong++ == 0) {
                    first = "offset " + std::to_string(offset) + ", width " + std::to_string(width)
                        + ": wrote " + std::to_string(value) + ", read " + std::to_string(read);
                }
            }
        }
    }
    CHECK(wrong == 0);
    CHECK(first == "");
}

TEST("the bytes hold each field as soon as it is written") {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 8);
    out.writeBits(0x5u, 3);
    CHECK(bytes == std::vector<uint8_t>{0x05});
    out.writeBits(0x1FFu, 9);
    CHECK(bytes == (std::vector<uint8_t>{0xFD, 0x0F}));
    out.writeU8(0xA5);
    CHECK(bytes == (std::vector<uint8_t>{0xFD, 0x5F, 0x0A}));
    CHECK(out.byteCount() == bytes.size());
}

TEST("integers are written low byte first, and floats and doubles keep their exact bits") {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 64);
    out.writeU64(0xF123456789ABCDEFull);
    out.writeU32(0x89ABCDEFu);
    const std::vector<uint8_t> written = {
        0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0xF1,
        0xEF, 0xCD, 0xAB, 0x89,
    };
    CHECK(bytes == written);
    BitReader wide(bytes.data(), bytes.size());
    CHECK(wide.readU64() == 0xF123456789ABCDEFull);
    CHECK(wide.readU32() == 0x89ABCDEFu);

    using Limits = std::numeric_limits<float>;
    const float values[] = {
        -0.0f, Limits::infinity(), -Limits::infinity(), floatOf(0x7FC12345u), floatOf(0xFF801234u),
        Limits::denorm_min(), 1.5f,
    };
    BitWriter floats(bytes, 64);
    floats.writeBits(0x5u, 3);
    for (const float value : values) floats.writeF32(value);
    // No float holds it.
    const double precise = 1.0 + std::numeric_limits<double>::epsilon();
    floats.writeF64(precise);

    BitReader in(bytes.data(), bytes.size());
    in.readBits(3);
    for (const float value : values) CHECK(rawOf(in.readF32()) == rawOf(value));
    CHECK(in.readF64() == precise);
    CHECK(!in.failed());
}

TEST("a fixed sequence of writes gives fixed bytes") {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 32);
    out.writeBits(0x5u, 3);
    out.writeU8(0xAB);
    out.writeBool(true);
    out.writeU16(0x1234);
    out.writeU32(0xDEADBEEFu);
    out.writeF32(1.0f);
    out.writeBits(0x3u, 2);
    out.writeU64(0x0102030405060708ull);
    // Bits go lowest first.
    const std::vector<uint8_t> packed = {
        0x5D, 0x4D, 0x23, 0xF1, 0xEE, 0xDB, 0xEA, 0x0D, 0x00, 0x00,
        0xF8, 0x33, 0xC2, 0x81, 0x41, 0x01, 0xC1, 0x80, 0x40, 0x00,
    };
    CHECK(bytes == packed);
}

TEST("a write past the capacity is refused, and a read past the end gives zero") {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 2);
    out.writeU8(0x11);
    CHECK(!out.overflowed());
    out.writeBits(0x1FFu, 9);
    CHECK(out.overflowed());
    out.writeU8(0x22);
    CHECK(out.overflowed());
    const uint8_t spliced[] = {0xFF};
    out.append(spliced, 1);
    CHECK(bytes == std::vector<uint8_t>{0x11, 0x22});
    CHECK(out.bitCount() == 16u);

    BitReader in(bytes.data(), bytes.size());
    CHECK(in.readU16() == 0x2211u);
    CHECK(!in.failed());
    CHECK(in.readBits(1) == 0u);
    CHECK(in.failed());
    CHECK(in.readU8() == 0u);
    CHECK(in.failed());

    // The end is inside this field, so nothing of it is read.
    BitReader part(bytes.data(), bytes.size());
    part.readBits(12);
    CHECK(part.readBits(5) == 0u);
    CHECK(part.failed());

    // The end is inside the high word. Zero, and not the low word alone.
    const uint8_t six[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    BitReader     cut(six, sizeof(six));
    CHECK(cut.readU64() == 0u);
    CHECK(cut.failed());
}

TEST("a reader begins at any bit that another one stood at, and at none past the end") {
    // Fields of 0 to 32 bits, so they begin at every place in a byte.
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 128);
    for (uint32_t width = 0; width <= 32; ++width) out.writeBits(0xA5C3F017u, width);
    REQUIRE(!out.overflowed());

    int wrong = 0;
    BitReader whole(bytes.data(), bytes.size());
    for (uint32_t width = 0; width <= 32; ++width) {
        const size_t   at    = whole.bitCount();
        const uint32_t value = whole.readBits(width);
        BitReader again(bytes.data(), bytes.size(), at);
        if (again.bitCount() != at || again.readBits(width) != value) ++wrong;
    }
    CHECK(wrong == 0);
    CHECK(whole.bitCount() == out.bitCount());

    BitReader end(bytes.data(), bytes.size(), 8 * bytes.size());
    CHECK(!end.failed());
    CHECK(end.readBits(1) == 0u);
    CHECK(end.failed());
    // A peer can send any position.
    for (const size_t past : {8 * bytes.size() + 1, 8 * bytes.size() + 8, std::numeric_limits<size_t>::max()}) {
        BitReader beyond(bytes.data(), bytes.size(), past);
        CHECK(beyond.failed());
        CHECK(beyond.readBits(0) == 0u);
        CHECK(beyond.readU32() == 0u);
    }
}

TEST("a field wider than 32 bits is refused by the writer and the reader") {
    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 16);
    out.writeBits(0x5u, 3);
    out.writeBits(0x1u, 33);
    CHECK(out.overflowed());

    const uint8_t data[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    BitReader     in(data, sizeof(data));
    CHECK(in.readBits(33) == 0u);
    CHECK(in.failed());
    // After a failure nothing more is read, even when the bytes are there.
    CHECK(in.readU8() == 0u);
}

TEST("bits appended from another stream read back in place") {
    std::vector<uint8_t> encoded;
    BitWriter            first(encoded, 8);
    first.writeU8(0xC3);
    first.writeBits(0x15u, 5);

    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 8);
    out.writeBits(0x6u, 3);
    out.append(encoded.data(), 13);
    out.writeBits(0x1u, 2);
    CHECK(out.bitCount() == 18u);

    BitReader in(bytes.data(), bytes.size());
    CHECK(in.readBits(3) == 0x6u);
    CHECK(in.readU8() == 0xC3u);
    CHECK(in.readBits(5) == 0x15u);
    CHECK(in.readBits(2) == 0x1u);
    CHECK(!in.failed());

    std::vector<uint8_t> small;
    BitWriter            tight(small, 1);
    tight.append(encoded.data(), 13);
    CHECK(tight.overflowed());
    CHECK(tight.bitCount() == 0u);
}

TEST("an append may fill a writer exactly but not go a bit past its capacity") {
    // 23 bits: two whole bytes and seven bits of a third.
    std::vector<uint8_t> encoded;
    BitWriter            source(encoded, 3);
    source.writeU16(0xA55Au);
    source.writeBits(0x4Du, 7);

    std::vector<uint8_t> bytes;
    BitWriter            out(bytes, 4);
    out.writeBits(0x1A5u, 9);
    out.append(encoded.data(), 23);
    CHECK(!out.overflowed());
    CHECK(out.bitCount() == 32u);
    BitReader in(bytes.data(), bytes.size());
    CHECK(in.readBits(9) == 0x1A5u);
    CHECK(in.readU16() == 0xA55Au);
    CHECK(in.readBits(7) == 0x4Du);
    CHECK(!in.failed());

    std::vector<uint8_t> more;
    BitWriter            past(more, 4);
    past.writeBits(0x1A5u, 10);
    past.append(encoded.data(), 23);
    CHECK(past.overflowed());
    CHECK(past.bitCount() == 10u);

    // The buffer holds no more than the append reads.
    const std::vector<uint8_t> two = {0x5A, 0xA5};
    std::vector<uint8_t>       whole;
    BitWriter                  exact(whole, 2);
    exact.append(two.data(), 16);
    CHECK(whole == two);
}
