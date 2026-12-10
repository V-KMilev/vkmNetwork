// The join token: proof that an address hears what is sent to it, and the hash under it.

#include <cstdint>
#include <limits>
#include <vector>

#include "vkm_network/address.h"
#include "vkm_network/detail/join_cookie.h"
#include "vkm_network/detail/sip_hash.h"

#include "vkm_test/check.h"

using Vkm::Network::Address;
using Vkm::Network::drawToken;
using Vkm::Network::JoinCookie;

TEST("sipHash24 gives the reference outputs its authors publish") {
    // Key 00 01 .. 0f, message 00 01 .. (n - 1), as the reference implementation's vectors; each output's bytes little-endian.
    const uint64_t k0 = 0x0706050403020100ull;
    const uint64_t k1 = 0x0F0E0D0C0B0A0908ull;
    const uint64_t expected[] = {
        0x726FDB47DD0E0E31ull, 0x74F839C593DC67FDull, 0x0D6C8009D9A94F5Aull, 0x85676696D7FB7E2Dull,
        0xCF2794E0277187B7ull, 0x18765564CD99A68Dull, 0xCBC9466E58FEE3CEull, 0xAB0200F58B01D137ull,
        0x93F5F5799A932462ull, 0x9E0082DF0BA9E4B0ull, 0x7A5DBBC594DDB9F3ull, 0xF4B32F46226BADA7ull,
        0x751E8FBC860EE5FBull, 0x14EA5627C0843D90ull, 0xF723CA908E7AF2EEull, 0xA129CA6149BE45E5ull,
    };
    std::vector<uint8_t> message;
    for (const uint64_t output : expected) {
        CHECK(Vkm::Network::sipHash24(k0, k1, message.data(), message.size()) == output);
        message.push_back(static_cast<uint8_t>(message.size()));
    }
    for (size_t i = message.size(); i < 63; ++i) message.push_back(static_cast<uint8_t>(i));
    CHECK(Vkm::Network::sipHash24(k0, k1, message.data(), message.size()) == 0x958A324CEB064572ull);
}

TEST("a join token is taken back from its address for one to two windows, and from nowhere else") {
    const Address client{0x0A000002u, 50000};
    const float   window = static_cast<float>(JoinCookie::WINDOW_SECONDS);
    const float   tick   = 1.0f / 1024.0f;  // a power of two, so the clock sums it exactly

    // Given as a window starts, ten windows in: taken through it and the next, to their last tick.
    JoinCookie cookie;
    for (int i = 0; i < 10; ++i) cookie.advance(window);
    const uint64_t token = cookie.issue(client);
    CHECK(cookie.accepts(client, token));
    CHECK(!cookie.accepts(Address{0x0A000003u, 50000}, token));
    CHECK(!cookie.accepts(Address{0x0A000002u, 50001}, token));
    CHECK(!cookie.accepts(client, token ^ 1u));
    cookie.advance(2.0f * window - tick);
    CHECK(cookie.accepts(client, token));

    // Given on that last tick, it lasts out the next window alone.
    const uint64_t late = cookie.issue(client);
    cookie.advance(tick);
    CHECK(!cookie.accepts(client, token));
    CHECK(cookie.accepts(client, late));
    cookie.advance(window - tick);
    CHECK(cookie.accepts(client, late));
    cookie.advance(tick);
    CHECK(!cookie.accepts(client, late));

    // Given in the first window, it lasts out the second.
    JoinCookie fresh;
    const uint64_t first = fresh.issue(client);
    fresh.advance(2.0f * window - tick);
    CHECK(fresh.accepts(client, first));
    fresh.advance(tick);
    CHECK(!fresh.accepts(client, first));
}

TEST("an advance by the largest float lapses every token given before it, and the clock goes on: one given after it is taken until the next") {
    const Address client{0x0A000002u, 50000};
    const float most = std::numeric_limits<float>::max();
    JoinCookie cookie;
    const uint64_t before = cookie.issue(client);
    cookie.advance(most);
    CHECK(!cookie.accepts(client, before));
    const uint64_t after = cookie.issue(client);
    CHECK(cookie.accepts(client, after));
    cookie.advance(most);
    CHECK(!cookie.accepts(client, after));
}

TEST("a cookie draws its own key when it is made: two give one address different tokens") {
    const Address    client{0x7F000001u, 4242};
    const JoinCookie first;
    const JoinCookie second;
    CHECK(first.issue(client) != second.issue(client));
    CHECK(!second.accepts(client, first.issue(client)));
}

TEST("a drawn token is not zero, two draws differ, and each of its 64 bits is drawn") {
    const uint64_t first  = drawToken();
    const uint64_t second = drawToken();
    CHECK(first != 0u);
    CHECK(second != 0u);
    CHECK(first != second);

    // Over 64 draws each bit is seen set and clear, but once in 2^57 runs.
    uint64_t set   = 0;
    uint64_t clear = 0;
    for (int i = 0; i < 64; ++i) {
        const uint64_t token = drawToken();
        set   |= token;
        clear |= ~token;
    }
    CHECK(set == ~uint64_t{0});
    CHECK(clear == ~uint64_t{0});
}
