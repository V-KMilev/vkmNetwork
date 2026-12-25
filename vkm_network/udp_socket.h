#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Vkm::Network {

struct Address;

/// A non-blocking UDP socket, the same on Windows and Linux.
class UdpSocket {
    public:
        static constexpr size_t MAX_DATAGRAM = 1200;  ///< In bytes, for sends and reads.

    public:
        UdpSocket() = default;
        ~UdpSocket();

        UdpSocket(const UdpSocket& other) = delete;
        UdpSocket& operator=(const UdpSocket& other) = delete;

        UdpSocket(UdpSocket && other) = delete;
        UdpSocket& operator=(UdpSocket && other) = delete;

    public:
        /**
         * @brief Bind a port on every interface.
         *
         * Anything already open is closed first.
         *
         * @param port    0 lets the system choose a free one.
         * @param backlog How many datagrams of MAX_DATAGRAM bytes may wait to be read. The first socket of a process that the system gives room for fewer logs it. 0 leaves the room to the system.
         * @return Whether the socket is open.
         */
        [[nodiscard]] bool open(uint16_t port, size_t backlog = 0);

        /**
         * @brief Close the socket.
         *
         * Safe when it is not open.
         */
        void close();

        /**
         * @brief Send @p size bytes to @p to, on an open socket (asserted).
         *
         * @param to    Never the null address (asserted).
         * @param bytes May be null only when @p size is zero (asserted).
         * @param size  At most MAX_DATAGRAM. Zero sends an empty datagram.
         * @return False when it is longer than MAX_DATAGRAM, logged once until close(), or when the system would not send it, logged once until a send succeeds.
         */
        bool send(const Address& to, const uint8_t* bytes, size_t size);

        /**
         * @brief Take one datagram, if one is waiting.
         *
         * One that is empty, longer than MAX_DATAGRAM or from the null address cannot be used. It returns true with @p out empty, so the caller can count it.
         *
         * @param out  Cleared, then filled with the payload.
         * @param from Filled with the sender's address.
         * @return False when nothing is waiting, when the socket is not open, or when the read failed, logged once until a read succeeds.
         */
        [[nodiscard]] bool receive(std::vector<uint8_t>& out, Address& from);

        /// Whether the last receive() failed, so that a datagram may still wait behind it.
        bool lastReadFailed() const { return m_lastReadFailed; }

        /// The port this socket is bound to, or zero while closed.
        uint16_t localPort() const { return m_port; }

        bool isOpen() const { return m_handle != INVALID; }

    private:
        /**
         * @brief What was already logged, so that a sender does not decide how much is.
         *
         * close() resets it.
         */
        struct Said {
            bool readFailed     = false;  ///< Also reset when a read succeeds.
            bool writeFailed    = false;  ///< Also reset when a send succeeds.
            bool refusedBig     = false;  ///< A send longer than MAX_DATAGRAM.
            bool droppedBig     = false;  ///< A datagram longer than MAX_DATAGRAM.
            bool droppedNowhere = false;  ///< A datagram from the null address.
        };

        static constexpr intptr_t INVALID = -1;  ///< No socket. The type holds the handles of both systems.

    private:
        intptr_t m_handle         = INVALID;
        uint16_t m_port           = 0;
        bool     m_lastReadFailed = false;
        Said     m_said;
};

} // namespace Vkm::Network
