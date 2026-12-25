// The join token, and the hash that makes it.

#include <cstdint>
#include <vector>

#include "vkm_network/address.h"
#include "vkm_network/detail/join_cookie.h"
#include "vkm_network/detail/sip_hash.h"

#include "vkm_test/check.h"

using Vkm::Network::Address;
using Vkm::Network::drawToken;
using Vkm::Network::JoinCookie;

TEST("sipHash24() gives the reference outputs that its authors publish") {
    // The reference implementation's test vectors: the key is 00 01 .. 0f, and the message is 00 01 .. (n - 1). Each output is read as little-endian.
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

TEST("drawToken() draws a new token each time, from all 64 bits") {
    const uint64_t first  = drawToken();
    const uint64_t second = drawToken();
    CHECK(first != 0u);
    CHECK(second != 0u);
    CHECK(first != second);

    // Over 64 draws, each bit is seen both set and clear, except in one of 2^57 runs.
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
