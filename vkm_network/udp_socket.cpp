#define VKM_LOG_CATEGORY "NET"

#include "vkm_network/udp_socket.h"

#include <atomic>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

#include "vkm_log/assert.h"
#include "vkm_log/logger.h"

#include "vkm_network/address.h"
#include "vkm_network/detail/winsock_api.h"

#if defined(_WIN32)
    using NativeSocket = SOCKET;
#else
    #include <arpa/inet.h>
    #include <errno.h>
    #include <fcntl.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <unistd.h>
    using NativeSocket = int;
#endif

namespace Vkm::Network {

namespace {

void closeSocket(NativeSocket handle);

bool wouldBlock();

bool messageTooLong();

std::string lastError();

#if defined(_WIN32)
void closeSocket(NativeSocket handle) { closesocket(handle); }
bool wouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }
bool messageTooLong() { return WSAGetLastError() == WSAEMSGSIZE; }
std::string lastError() { return "Winsock error " + std::to_string(WSAGetLastError()); }
#else
void closeSocket(NativeSocket handle) { ::close(handle); }
bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK; }
bool messageTooLong() { return errno == EMSGSIZE; }
std::string lastError() { return std::strerror(errno); }
#endif

sockaddr_in toSockaddr(const Address& address) {
    sockaddr_in out{};
    out.sin_family      = AF_INET;
    out.sin_addr.s_addr = htonl(address.ipv4);
    out.sin_port        = htons(address.port);
    return out;
}

std::atomic<bool> s_saidLess{false};  ///< Whether a socket has said that the system gives less room than it asked for. Once a process is enough, as each open would say it again.

size_t askForRoom(NativeSocket handle, size_t bytes) {
    // What open() asks for fits an int, which is what the system takes.
    int room = static_cast<int>(bytes);
    // When this fails, the room read back is what the socket had.
    ::setsockopt(handle, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&room), sizeof(room));
    socklen_t size = sizeof(room);
    if (::getsockopt(handle, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&room), &size) != 0) return 0;
#if !defined(_WIN32)
    // Linux doubles what it is asked for, as room for its bookkeeping, and answers with the double.
    room /= 2;
#endif
    return static_cast<size_t>(room);
}

} // namespace

UdpSocket::~UdpSocket() {
    close();
}

bool UdpSocket::open(uint16_t port, size_t backlog) {
    close();
    if (!ensureWinsock()) return false;

    // Not inherited by programs this process starts, which would keep the port in use after close(). Windows' socket() sets WSA_FLAG_OVERLAPPED too.
#if defined(_WIN32)
    const NativeSocket handle = ::WSASocketW(
        AF_INET,
        SOCK_DGRAM,
        IPPROTO_UDP,
        nullptr,
        0,
        WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT
    );
#else
    const NativeSocket handle = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
#endif
    if (handle == static_cast<NativeSocket>(INVALID)) {
        LOG_ERROR("Could not create a UDP socket: %s", lastError().c_str());
        return false;
    }

    sockaddr_in local{};
    local.sin_family      = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port        = htons(port);

    if (::bind(handle, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        LOG_ERROR("Could not bind port %u: %s", port, lastError().c_str());
        closeSocket(handle);
        return false;
    }

#if defined(_WIN32)
    // An ICMP "port unreachable" from one dead peer would fail the next read, which may be a live one's.
    BOOL reportUnreachable = FALSE;
    DWORD ignored = 0;
    const bool reportingOff = ::WSAIoctl(
        handle,
        SIO_UDP_CONNRESET,
        &reportUnreachable,
        sizeof(reportUnreachable),
        nullptr,
        0,
        &ignored,
        nullptr,
        nullptr
    ) == 0;
    if (!reportingOff) {
        LOG_WARNING(
            "Could not turn off connection-reset reporting (%s); a peer that goes "
            "away will cut this socket's reads short",
            lastError().c_str()
        );
    }

    u_long nonBlocking = 1;
    const bool set     = ioctlsocket(handle, FIONBIO, &nonBlocking) == 0;
#else
    const int flags = ::fcntl(handle, F_GETFL, 0);
    const bool set  = flags != -1 && ::fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
    if (!set) {
        LOG_ERROR(
            "A UDP socket would not go non-blocking (%s), and a blocking one would stall the frame",
            lastError().c_str()
        );
        closeSocket(handle);
        return false;
    }

    sockaddr_in bound{};
    socklen_t boundSize = sizeof(bound);
    if (::getsockname(handle, reinterpret_cast<sockaddr*>(&bound), &boundSize) != 0) {
        LOG_ERROR("A UDP socket would not say which port it took: %s", lastError().c_str());
        closeSocket(handle);
        return false;
    }

    m_handle = static_cast<intptr_t>(handle);
    m_port   = ntohs(bound.sin_port);

    if (backlog > 0) {
        constexpr size_t MOST = std::numeric_limits<int>::max() / MAX_DATAGRAM;
        const size_t asked = (backlog < MOST ? backlog : MOST) * MAX_DATAGRAM;
        const size_t given = askForRoom(handle, asked);
        if (given < asked && !s_saidLess.exchange(true)) {
            LOG_INFO(
                "The system holds %zu bytes of waiting datagrams for a socket, not the %zu asked for; "
                "what comes on top of them is lost. On Linux, net.core.rmem_max raises it. "
                "Said once, for the first socket that gets less",
                given,
                asked
            );
        }
    }
    return true;
}

void UdpSocket::close() {
    if (m_handle == INVALID) return;

    closeSocket(static_cast<NativeSocket>(m_handle));
    m_handle = INVALID;
    m_port   = 0;
    m_said   = {};
}

bool UdpSocket::send(const Address& to, const uint8_t* bytes, size_t size) {
    VKM_ASSERT(isOpen(), "a socket sends once it is open");
    VKM_ASSERT(to, "a datagram goes somewhere, not to %s", to.toString().c_str());
    VKM_ASSERT(bytes || size == 0, "%zu bytes to send are somewhere, not at null", size);

    if (size > MAX_DATAGRAM) {
        if (!std::exchange(m_said.refusedBig, true)) {
            LOG_ERROR(
                "Refusing a %zu byte datagram: past %zu a path may fragment it, and "
                "one lost fragment loses all of it; further oversized sends on this socket are not repeated",
                size,
                MAX_DATAGRAM
            );
        }
        return false;
    }

    const sockaddr_in target = toSockaddr(to);
    const auto written = ::sendto(
        static_cast<NativeSocket>(m_handle),
        reinterpret_cast<const char*>(bytes),
        static_cast<int>(size),
        0,
        reinterpret_cast<const sockaddr*>(&target),
        sizeof(target)
    );
    if (written < 0 || static_cast<size_t>(written) != size) {
        if (!std::exchange(m_said.writeFailed, true)) {
            // Read before another call to the system can change it.
            const std::string reason = written < 0 ? lastError() : "only part of it went";
            LOG_WARNING(
                "A UDP send to %s failed (%s); further failures on this socket "
                "are not repeated until one succeeds",
                to.toString().c_str(),
                reason.c_str()
            );
        }
        return false;
    }
    m_said.writeFailed = false;
    return true;
}

bool UdpSocket::receive(std::vector<uint8_t>& out, Address& from) {
    out.clear();
    m_lastReadFailed = false;
    if (m_handle == INVALID) return false;

    // One byte over the limit tells a datagram that was cut from one that fits.
    uint8_t     buffer[MAX_DATAGRAM + 1];
    sockaddr_in sender{};
    socklen_t senderSize = sizeof(sender);

    const auto read = ::recvfrom(
        static_cast<NativeSocket>(m_handle),
        reinterpret_cast<char*>(buffer),
        sizeof(buffer),
        0,
        reinterpret_cast<sockaddr*>(&sender),
        &senderSize
    );

    // Windows reports a datagram that is too long as an error. POSIX cuts it.
    const bool oversized = read < 0 ? messageTooLong() : static_cast<size_t>(read) > MAX_DATAGRAM;
    if (read < 0 && !oversized) {
        m_lastReadFailed = !wouldBlock();
        if (m_lastReadFailed && !std::exchange(m_said.readFailed, true)) {
            LOG_WARNING(
                "A UDP read failed (%s); further failures on this socket are not repeated until one succeeds",
                lastError().c_str()
            );
        }
        return false;
    }
    m_said.readFailed = false;

    from.ipv4 = ntohl(sender.sin_addr.s_addr);
    from.port = ntohs(sender.sin_port);

    // No size is logged, because the read does not tell the real one.
    if (oversized) {
        if (!std::exchange(m_said.droppedBig, true)) {
            LOG_WARNING(
                "Dropping a datagram larger than the %zu bytes this end reads; "
                "further oversized ones on this socket are not repeated",
                MAX_DATAGRAM
            );
        }
        return true;
    }
    if (!from) {
        if (!std::exchange(m_said.droppedNowhere, true)) {
            LOG_WARNING(
                "Dropping a datagram from %s, where no answer can go; "
                "further ones on this socket are not repeated",
                from.toString().c_str()
            );
        }
        return true;
    }
    out.assign(buffer, buffer + read);
    return true;
}

} // namespace Vkm::Network
