#pragma once

// The only way to Winsock. WIN32_LEAN_AND_MEAN keeps Winsock 1, which would clash, out of windows.h. NOMINMAX keeps out the min and max macros, and NOGDI macros with plain names such as ERROR.
#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef NOGDI
        #define NOGDI
    #endif

    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <mswsock.h>  // SIO_UDP_CONNRESET
#endif

namespace Vkm::Network {

/**
 * @brief Start Winsock, once for the process.
 *
 * Call it before any Winsock function, host lookups too.
 *
 * It is never stopped, because an address may be resolved after the last socket has closed. On other systems this does nothing.
 *
 * @return False when Winsock would not start. True on other systems.
 */
bool ensureWinsock();

} // namespace Vkm::Network
