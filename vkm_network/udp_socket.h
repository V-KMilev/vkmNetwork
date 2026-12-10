#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Vkm::Network {

struct Address;

/// A non-blocking UDP socket, the same on Windows and Linux.
class UdpSocket {
    public:
        static constexpr size_t MAX_DATAGRAM = 1200;  ///< The largest datagram this sends or takes, in bytes.

    public:
        UdpSocket() = default;
        ~UdpSocket();

        UdpSocket(const UdpSocket& other) = delete;
        UdpSocket& operator=(const UdpSocket& other) = delete;

        UdpSocket(UdpSocket && other) = delete;
        UdpSocket& operator=(UdpSocket && other) = delete;

    public:
        /**
         * @brief Take a port and start listening on every interface, closing first what it had open.
         *
         * @param port Port to bind, or 0 to let the system choose a free one.
         * @return Whether the socket is open.
         */
        [[nodiscard]] bool open(uint16_t port);

        /// Close it; safe on one never opened, or closed already.
        void close();

        /**
         * @brief Send @p size bytes to @p to, on an open socket (asserted).
         *
         * @param to    Where it goes; never the null address (asserted).
         * @param bytes The datagram; null only when @p size is zero (asserted).
         * @param size  Its length, at most MAX_DATAGRAM; zero sends an empty datagram.
         * @return False when it is past MAX_DATAGRAM, said once until close(), or the system would not send it, said once until a send goes.
         */
        bool send(const Address& to, const uint8_t* bytes, size_t size);

        /**
         * @brief Take the next datagram, if one is waiting.
         *
         * One datagram per call. One that is empty, past MAX_DATAGRAM, or from the null address, where no answer can go, answers true with @p out empty, so a caller's per-frame read bound counts it.
         *
         * @param out  Filled with the payload; cleared first.
         * @param from Filled with where it came from.
         * @return False when nothing is waiting, which is not an error, when the socket is not open, or when the read failed, said once until a read succeeds.
         */
        [[nodiscard]] bool receive(std::vector<uint8_t>& out, Address& from);

        /// The port this is bound to, the one the system picked when open() was given zero; zero while closed.
        uint16_t localPort() const { return m_port; }

        bool isOpen() const { return m_handle != INVALID; }

    private:
        /// What the socket has said once, so it is not said at the rate it happens; each until close().
        struct Said {
            bool readFailed     = false;  ///< Until a read succeeds, too.
            bool writeFailed    = false;  ///< Until a send goes, too.
            bool refusedBig     = false;  ///< A send past MAX_DATAGRAM.
            bool droppedBig     = false;  ///< A datagram past MAX_DATAGRAM.
            bool droppedNowhere = false;  ///< A datagram from the null address.
        };

        static constexpr intptr_t INVALID = -1;  ///< Sentinel for "no socket", held wide enough for POSIX and Windows.

    private:
        intptr_t m_handle = INVALID;
        uint16_t m_port   = 0;
        Said     m_said;
};

} // namespace Vkm::Network
