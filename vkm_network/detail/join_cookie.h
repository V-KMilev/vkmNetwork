#pragma once

#include <cstdint>

#include "vkm_network/link.h"

namespace Vkm::Network {

struct Address;

/**
 * @brief Draw a number that nobody can guess, from std::random_device.
 *
 * Never zero, which means no token.
 */
uint64_t drawToken();

/**
 * @brief Makes the tokens that prove an address hears what is sent to it.
 *
 * It keeps nothing per address, only a key and a clock.
 *
 * See docs/how-it-works.md, "The join token".
 */
class JoinCookie {
    public:
        static constexpr double WINDOW_SECONDS = TIMEOUT_SECONDS;  ///< A token is good in its window and in the next one, so at least as long as a guest tries to join.

    public:
        JoinCookie();
        ~JoinCookie() = default;

        JoinCookie(const JoinCookie& other) = default;
        JoinCookie& operator=(const JoinCookie& other) = default;

        JoinCookie(JoinCookie && other) = default;
        JoinCookie& operator=(JoinCookie && other) = default;

    public:
        /**
         * @brief Move the clock on by @p seconds, a time that isTime() accepts.
         *
         * At most two windows of it count, by which every token given has lapsed.
         */
        void advance(float seconds);

        /// The token that @p to must echo.
        uint64_t issue(const Address& to) const;

        /// Whether @p token is the one issue() gave @p from in this window or the last.
        bool accepts(const Address& from, uint64_t token) const;

    private:
        uint64_t window() const;

        uint64_t forWindow(const Address& address, uint64_t window) const;

    private:
        uint64_t m_k0      = 0;
        uint64_t m_k1      = 0;
        double   m_seconds = 0.0;  ///< Seconds since it was made, as advance() counts them.
};

} // namespace Vkm::Network
