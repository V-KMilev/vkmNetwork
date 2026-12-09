#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Vkm::Network {

/**
 * @brief Packs fields into a byte buffer, bit by bit.
 *
 * A write that does not fit is refused, and overflowed() is true from then on.
 */
class BitWriter {
    public:
        /**
         * @brief Write into @p bytes, at most @p capacity of them.
         *
         * @param bytes    Emptied first. It then always holds the stream so far, with the unused bits of the last byte at zero.
         * @param capacity The most bytes the packet may have.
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
         * @param value Bits above @p width are ignored.
         * @param width 0 to 32. More is refused, like a write that does not fit.
         */
        void writeBits(uint32_t value, uint32_t width) {
            if (width > 32 || m_bit + width > m_capacity * 8u) {
                m_overflowed = true;
                return;
            }

            // Fill the last byte's free bits, then add the bytes the rest needs.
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

        /// Write two 32-bit fields, the low one first.
        void writeU64(uint64_t value) {
            writeBits(static_cast<uint32_t>(value), 32);
            writeBits(static_cast<uint32_t>(value >> 32), 32);
        }

        /// Write the exact 32 bits of a float.
        void writeF32(float value) {
            uint32_t raw = 0;
            std::memcpy(&raw, &value, sizeof(raw));
            writeBits(raw, 32);
        }

        /// Write the exact 64 bits of a double, as writeU64() does.
        void writeF64(double value) {
            uint64_t raw = 0;
            std::memcpy(&raw, &value, sizeof(raw));
            writeU64(raw);
        }

        /**
         * @brief Write the first @p count bits of @p bytes.
         *
         * @param bytes The encoded bits, first bit first.
         * @param count How many bits to take. It need not be whole bytes.
         */
        void append(const uint8_t* bytes, size_t count) {
            if (m_bit + count > m_capacity * 8u) {
                m_overflowed = true;
                return;
            }

            size_t done = 0;
            for (; done + 8 <= count; done += 8) writeBits(bytes[done >> 3], 8);
            if (done < count) writeBits(bytes[done >> 3], static_cast<uint32_t>(count - done));
        }

        /// The bits written so far.
        size_t bitCount() const { return m_bit; }

        /// The bytes that hold them.
        size_t byteCount() const { return (m_bit + 7u) >> 3; }

        /// Whether any write has been refused.
        bool overflowed() const { return m_overflowed; }

    private:
        std::vector<uint8_t>& m_bytes;

        size_t m_capacity   = 0;
        size_t m_bit        = 0;
        bool   m_overflowed = false;
};

/**
 * @brief Reads what a BitWriter wrote, in the same order.
 *
 * A read past the end returns zero, and failed() is true from then on.
 */
class BitReader {
    public:
        /**
         * @brief Read what a BitWriter put into @p bytes.
         *
         * @param bytes They must outlive the reader.
         * @param size  How many there are.
         * @param from  The bit to begin at, as bitCount() gave it. One past the end fails, like a read past the end.
         */
        BitReader(const uint8_t* bytes, size_t size, size_t from = 0)
            : m_bytes(bytes)
            , m_size(size)
            , m_bit(from & ~size_t{7})
            , m_next(from >> 3)
            , m_failed(from > size * 8u)
        {
            readBits(static_cast<uint32_t>(from & 7u));
        }

        ~BitReader() = default;

        BitReader(const BitReader& other) = delete;
        BitReader& operator=(const BitReader& other) = delete;

        BitReader(BitReader && other) = delete;
        BitReader& operator=(BitReader && other) = delete;

    public:
        /**
         * @brief Read the next @p width bits.
         *
         * @param width 0 to 32. More fails, like a read past the end.
         * @return The bits, the first one read lowest. Zero once a read has failed.
         */
        uint32_t readBits(uint32_t width) {
            if (width > 32 || m_failed || m_bit + width > m_size * 8u) {
                m_failed = true;
                return 0;
            }

            // The check above keeps every loaded byte inside the buffer.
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
         * @brief Read what writeU64() wrote.
         *
         * @return Zero once a read has failed, even if only one half is missing.
         */
        uint64_t readU64() {
            // In two statements, because one expression may read them in either order.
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

        double readF64() {
            const uint64_t raw = readU64();
            double value = 0.0;
            std::memcpy(&value, &raw, sizeof(value));
            return value;
        }

        /// Whether a read went past the end, or asked for more than 32 bits.
        bool failed() const { return m_failed; }

        /// Where the next read begins, in bits from the start.
        size_t bitCount() const { return m_bit; }

        /// The whole bytes that the reads so far have touched.
        size_t byteCount() const { return (m_bit + 7u) >> 3; }

    private:
        const uint8_t* m_bytes = nullptr;

        size_t   m_size     = 0;
        size_t   m_bit      = 0;
        size_t   m_next     = 0;  ///< The next byte to load into m_word.
        uint64_t m_word     = 0;  ///< Loaded but not read yet, lowest first.
        uint32_t m_wordBits = 0;
        bool     m_failed   = false;
};

} // namespace Vkm::Network
