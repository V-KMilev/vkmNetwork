#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Vkm::Network {

/**
 * @brief Packs fields to the bit into a byte buffer.
 *
 * A field costs its width, not its type's size: a flag is one bit. A write past the capacity is refused and sets the sticky overflowed(), so a caller asks once whether it all fit.
 */
class BitWriter {
    public:
        /**
         * @brief Write into @p bytes, filling at most @p capacity of them.
         *
         * @param bytes    Emptied, then the stream so far, the last byte's unwritten bits zero.
         * @param capacity The packet's ceiling, in bytes.
         */
        BitWriter(std::vector<uint8_t>& bytes, size_t capacity)
            : m_bytes(bytes)
            , m_capacity(capacity)
        {
            m_bytes.clear();
            m_bytes.reserve(capacity);
        }

        ~BitWriter() = default;

        BitWriter(const BitWriter& other) = delete;
        BitWriter& operator=(const BitWriter& other) = delete;

        BitWriter(BitWriter && other) = delete;
        BitWriter& operator=(BitWriter && other) = delete;

    public:
        /**
         * @brief Write the low @p width bits of @p value.
         *
         * @param value Value to write; bits above @p width are ignored.
         * @param width 1 to 32; 0 writes nothing, and past 32 is refused as an overflow is.
         */
        void writeBits(uint32_t value, uint32_t width) {
            if (width > 32 || m_bit + width > m_capacity * 8u) {
                m_overflowed = true;
                return;
            }

            // Into the last byte's free bits, then into as many new bytes as the field reaches.
            const uint32_t used = static_cast<uint32_t>(m_bit & 7u);
            const size_t grow = ((m_bit + width + 7u) >> 3) - byteCount();
            uint64_t field = (static_cast<uint64_t>(value) & ((uint64_t{1} << width) - 1u)) << used;

            m_bit += width;
            if (used > 0) {
                m_bytes.back() |= static_cast<uint8_t>(field);
                field >>= 8;
            }
            for (size_t i = 0; i < grow; ++i, field >>= 8) m_bytes.push_back(static_cast<uint8_t>(field));
        }

        void writeBool(bool value)    { writeBits(value ? 1u : 0u, 1); }
        void writeU8(uint8_t value)   { writeBits(value, 8); }
        void writeU16(uint16_t value) { writeBits(value, 16); }
        void writeU32(uint32_t value) { writeBits(value, 32); }

        /// Two words, as the field width is capped at 32, low first, so its bits go lowest first as every field's do.
        void writeU64(uint64_t value) {
            writeBits(static_cast<uint32_t>(value), 32);
            writeBits(static_cast<uint32_t>(value >> 32), 32);
        }

        /// A float as its exact bits, for the values quantization would spoil.
        void writeF32(float value) {
            uint32_t raw = 0;
            std::memcpy(&raw, &value, sizeof(raw));
            writeBits(raw, 32);
        }

        /**
         * @brief Write @p count bits from @p bytes, starting at its first bit.
         *
         * For splicing something already encoded, which need not be a whole number of bytes.
         *
         * @param bytes Buffer holding the encoded bits, first bit first.
         * @param count Bits to take from it.
         */
        void append(const uint8_t* bytes, size_t count) {
            if (m_bit + count > m_capacity * 8u) {
                m_overflowed = true;
                return;
            }

            // A byte at a time, as the source was laid down.
            size_t done = 0;
            for (; done + 8 <= count; done += 8) writeBits(bytes[done >> 3], 8);
            if (done < count) writeBits(bytes[done >> 3], static_cast<uint32_t>(count - done));
        }

        /// Bits written so far.
        size_t bitCount() const { return m_bit; }

        /// Whole bytes needed to carry what has been written.
        size_t byteCount() const { return (m_bit + 7u) >> 3; }

        /// Whether any write since construction was refused.
        bool overflowed() const { return m_overflowed; }

    private:
        std::vector<uint8_t>& m_bytes;

        size_t m_capacity   = 0;
        size_t m_bit        = 0;
        bool   m_overflowed = false;
};

/**
 * @brief Reads back what a BitWriter wrote, in the same order.
 *
 * A read past the end fails, reads zero and sets the sticky failed(), so a decoder asks once when it is done.
 */
class BitReader {
    public:
        BitReader(const uint8_t* bytes, size_t size) : m_bytes(bytes), m_size(size) {}

        ~BitReader() = default;

        BitReader(const BitReader& other) = delete;
        BitReader& operator=(const BitReader& other) = delete;

        BitReader(BitReader && other) = delete;
        BitReader& operator=(BitReader && other) = delete;

    public:
        /**
         * @brief Read the next @p width bits.
         *
         * @param width 1 to 32; 0 reads nothing, and past 32 fails as a read past the end does.
         * @return The bits, low first; zero once the reader has failed.
         */
        uint32_t readBits(uint32_t width) {
            if (width > 32 || m_failed || m_bit + width > m_size * 8u) {
                m_failed = true;
                return 0;
            }

            // The bound above keeps every byte loaded inside the buffer.
            while (m_wordBits < width) {
                m_word     |= static_cast<uint64_t>(m_bytes[m_next++]) << m_wordBits;
                m_wordBits += 8;
            }
            const uint32_t value = static_cast<uint32_t>(m_word & ((uint64_t{1} << width) - 1u));
            m_word     >>= width;
            m_wordBits  -= width;
            m_bit       += width;
            return value;
        }

        bool     readBool() { return readBits(1) != 0; }
        uint8_t  readU8()   { return static_cast<uint8_t>(readBits(8)); }
        uint16_t readU16()  { return static_cast<uint16_t>(readBits(16)); }
        uint32_t readU32()  { return readBits(32); }

        /**
         * @brief Read back the pair writeU64 wrote, low half first.
         *
         * @return The value; zero once the reader has failed, in either half.
         */
        uint64_t readU64() {
            // Into named locals: two reads in one expression would run in an order the compiler picks.
            const uint64_t low  = readBits(32);
            const uint64_t high = readBits(32);
            return m_failed ? 0 : (high << 32) | low;
        }

        float readF32() {
            const uint32_t raw = readBits(32);
            float value = 0.0f;
            std::memcpy(&value, &raw, sizeof(value));
            return value;
        }

        /// Whether a read was refused: past the end, or wider than 32 bits.
        bool failed() const { return m_failed; }

        /// Whole bytes the reads so far reach into: where what follows them, byte-aligned, starts.
        size_t byteCount() const { return (m_bit + 7u) >> 3; }

    private:
        const uint8_t* m_bytes = nullptr;

        size_t   m_size     = 0;
        size_t   m_bit      = 0;
        size_t   m_next     = 0;  ///< Next byte to load into the word.
        uint64_t m_word     = 0;  ///< Loaded bits not yet read, lowest first.
        uint32_t m_wordBits = 0;
        bool     m_failed   = false;
};

} // namespace Vkm::Network
