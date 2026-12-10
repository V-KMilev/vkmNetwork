#pragma once

#include <cstdint>

namespace Vkm::Network {

struct Address;

/// A number nobody can guess, drawn from std::random_device, and never zero, which reads as no token: for a peer to echo, or a key.
uint64_t drawToken();

/**
 * @brief The token a host gives an address that asks to join, and takes back as proof that the address hears what is sent to it.
 *
 * It keeps nothing per address, only its key and its clock: a token is good for its window and the next, and a cookie made again voids every token given before. See docs/how-it-works.md, "The join token".
 */
class JoinCookie {
    public:
        static constexpr double WINDOW_SECONDS = 10.0;  ///< How long one window lasts: a token is taken back for one to two, longer than the round trip of a guest that joins before it gives up, and short, so one seen lapses soon.

    public:
        JoinCookie();
        ~JoinCookie() = default;

        JoinCookie(const JoinCookie& other) = default;
        JoinCookie& operator=(const JoinCookie& other) = default;

        JoinCookie(JoinCookie && other) = default;
        JoinCookie& operator=(JoinCookie && other) = default;

    public:
        /// Move the clock on by @p seconds, a time as isTime() says, of which at most two windows count: past them every token given has lapsed whatever is added.
        void advance(float seconds);

        /// The token for @p to, for the reply to carry and the address to echo.
        uint64_t issue(const Address& to) const;

        /// Whether @p token is one issue() gave @p from, this window or the last: proof that the address heard the reply that carried it.
        bool accepts(const Address& from, uint64_t token) const;

    private:
        uint64_t window() const;

        uint64_t forWindow(const Address& address, uint64_t window) const;

    private:
        uint64_t m_k0      = 0;
        uint64_t m_k1      = 0;
        double   m_seconds = 0.0;  ///< Since it was made, as advance() counts them.
};

} // namespace Vkm::Network
