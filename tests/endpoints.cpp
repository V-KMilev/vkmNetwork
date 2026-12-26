// Host and Guest over the loopback.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
    #include "vkm_network/detail/winsock_api.h"

    #include <tlhelp32.h>
#else
    #include <sys/resource.h>
    #include <sys/socket.h>
    #include <unistd.h>

    #include "descriptor.h"
#endif

#include "vkm_log/assert.h"

#include "vkm_network/address.h"
#include "vkm_network/bit_stream.h"
#include "vkm_network/guest.h"
#include "vkm_network/host.h"
#include "vkm_network/link.h"
#include "vkm_network/udp_socket.h"
#include "vkm_network/detail/join_cookie.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/reliable_messages.h"

#include "vkm_test/check.h"
#include "vkm_test/scratch.h"

namespace {

using Vkm::Network::Address;
using Vkm::Network::HOST_BACKLOG;
using Vkm::Network::Ending;
using Vkm::Network::Guest;
using Vkm::Network::Host;
using Vkm::Network::JoinCookie;
using Vkm::Network::KEEPALIVE_SECONDS;
using Vkm::Network::MAX_PAYLOAD;
using Vkm::Network::NO_PEER;
using Vkm::Network::PeerId;
using Vkm::Network::Refusal;
using Vkm::Network::TIMEOUT_SECONDS;
using Vkm::Network::UdpSocket;
using Vkm::Network::readLittleEndian;
using Vkm::Network::writeLittleEndian;

using Bytes = std::vector<uint8_t>;

constexpr uint32_t PROTOCOL = 7;
constexpr float    FRAME    = 0.01f;  ///< The seconds that one frame passes to each end.
constexpr size_t   BACKLOG  = 64;     ///< For the tests that use up what an update may read.

int updatesPast(double seconds, float step) {
    REQUIRE(step <= KEEPALIVE_SECONDS);
    // In double, as an end's sum is.
    return static_cast<int>(std::floor(seconds / static_cast<double>(step))) + 1;
}

// The datagrams as another build would write them: the tag "vn", the version, the kind and the token. The kinds up to the Refuse are the same in every version.
constexpr uint8_t HELLO     = 1;
constexpr uint8_t CHALLENGE = 2;
constexpr uint8_t REFUSE    = 3;
constexpr uint8_t WELCOME   = 4;
constexpr uint8_t DATA      = 5;
constexpr uint8_t GOODBYE   = 6;

const Bytes SAID_HELLO   = {'h', 'e', 'l', 'l', 'o'};
const Bytes SAID_WELCOME = {'w', 'e', 'l', 'c', 'o', 'm', 'e'};
const Bytes SAID_NO      = {'n', 'o'};

Address loopback(uint16_t port) { return Address{0x7F000001u, port}; }

Bytes datagram(uint8_t kind, uint64_t token, const Bytes& rest = {}, uint8_t version = 1) {
    Bytes bytes(12);
    bytes[0] = 'v';
    bytes[1] = 'n';
    bytes[2] = version;
    bytes[3] = kind;
    writeLittleEndian(&bytes[4], token);
    bytes.insert(bytes.end(), rest.begin(), rest.end());
    return bytes;
}

Bytes helloBody(uint32_t protocol, const Bytes& said = SAID_HELLO) {
    Bytes bytes(4);
    writeLittleEndian(&bytes[0], protocol);
    bytes.insert(bytes.end(), said.begin(), said.end());
    return bytes;
}

uint64_t tokenOf(const Bytes& bytes) { return readLittleEndian<uint64_t>(&bytes[4]); }

template <typename Event>
std::vector<Bytes> bytesOf(const std::vector<Event>& events, typename Event::Kind kind) {
    std::vector<Bytes> bytes;
    for (const auto& e : events) {
        if (e.kind == kind && !e.bytes.empty()) bytes.push_back(e.bytes);
    }
    return bytes;
}

template <typename Event>
std::vector<uint16_t> acknowledgedIn(const std::vector<Event>& events) {
    std::vector<uint16_t> acknowledged;
    for (const auto& e : events) {
        acknowledged.insert(acknowledged.end(), e.acknowledged.begin(), e.acknowledged.end());
    }
    return acknowledged;
}

void land() {
    static UdpSocket s_mark;
    if (!s_mark.isOpen()) REQUIRE(s_mark.open(0));
    // The loopback keeps the order, so all that was sent before has landed once a later datagram has.
    const uint8_t mark = 0;
    REQUIRE(s_mark.send(loopback(s_mark.localPort()), &mark, 1));
    Bytes   bytes;
    Address from;
    WAIT_FOR(s_mark.receive(bytes, from));
}

Bytes receiveNext(UdpSocket& socket, Address* from = nullptr) {
    land();
    Bytes   bytes;
    Address sender;
    if (!socket.receive(bytes, sender)) return {};
    if (from) *from = sender;
    return bytes;
}

size_t receiveAll(UdpSocket& socket) {
    size_t received = 0;
    while (!receiveNext(socket).empty()) ++received;
    return received;
}

void spendReads(UdpSocket& raw, const Address& at, const std::function<void()>& poll) {
    // The end drops these, and each takes one of the reads that BACKLOG gives it.
    const Bytes junk = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};
    for (size_t i = 0; i < BACKLOG; ++i) REQUIRE(raw.send(at, junk.data(), junk.size()));
    land();
    poll();
}

struct Ends {
    Host  host;
    Guest guest;

    std::vector<Host::Event>  atHost;
    std::vector<Guest::Event> atGuest;

    bool   admitting = true;     ///< Whether a Join is admitted with SAID_WELCOME, or refused with SAID_NO.
    PeerId peer      = NO_PEER;  ///< The guest's id, once it is admitted.
    size_t backlog;              ///< Of both ends.

    explicit Ends(size_t room = HOST_BACKLOG)
        : backlog(room)
    {
        REQUIRE(host.open(0, PROTOCOL, backlog));
    }

    void connect(const Address& to, uint32_t protocol = PROTOCOL) {
        REQUIRE(guest.connect(to, protocol, SAID_HELLO.data(), SAID_HELLO.size(), backlog));
    }

    void connect() { connect(loopback(host.localPort())); }

    void pollHost(float seconds) {
        host.update(seconds);
        Host::Event event;
        while (host.poll(event)) {
            if (event.kind == Host::Event::Kind::Join && admitting) {
                peer = host.admit(event, SAID_WELCOME.data(), SAID_WELCOME.size());
            } else if (event.kind == Host::Event::Kind::Join) {
                host.refuse(event, SAID_NO.data(), SAID_NO.size());
            }
            atHost.push_back(event);
        }
    }

    void pollGuest(float seconds) {
        guest.update(seconds);
        Guest::Event event;
        while (guest.poll(event)) atGuest.push_back(event);
    }

    bool frame(float seconds = FRAME, const std::function<void()>& between = {}) {
        land();
        pollHost(seconds);
        land();
        if (between) between();
        land();
        pollGuest(seconds);
        // So that a test can wait with WAIT_FOR(ends.frame() && ...).
        return true;
    }

    void listen(const std::function<void()>& between = {}) {
        // The longest exchange that takes no time: Hello, Challenge, Hello, Welcome, Data. Through a relay, each takes two frames at most.
        constexpr int EXCHANGE = 5;
        // No time passes, so what was sent arrives and is answered, and nothing new falls due.
        for (int i = 0; i < 2 * EXCHANGE; ++i) frame(0.0f, between);
    }

    bool welcomed() const { return count(Guest::Event::Kind::Welcome) > 0; }

    // The host's sends go out once it has heard from the guest.
    bool joined() const { return welcomed() && count(Host::Event::Kind::Payload) > 0; }

    size_t count(Host::Event::Kind kind) const {
        return static_cast<size_t>(
            std::count_if(atHost.begin(), atHost.end(), [&](const Host::Event& e) { return e.kind == kind; })
        );
    }

    size_t count(Guest::Event::Kind kind) const {
        return static_cast<size_t>(
            std::count_if(
                atGuest.begin(),
                atGuest.end(),
                [&](const Guest::Event& e) { return e.kind == kind; }
            )
        );
    }

    std::vector<Bytes> payloadsAtHost() const { return bytesOf(atHost, Host::Event::Kind::Payload); }
    std::vector<Bytes> payloadsAtGuest() const { return bytesOf(atGuest, Guest::Event::Kind::Payload); }
    std::vector<Bytes> messagesAtHost() const { return bytesOf(atHost, Host::Event::Kind::Message); }
    std::vector<Bytes> messagesAtGuest() const { return bytesOf(atGuest, Guest::Event::Kind::Message); }

    Bytes answer(UdpSocket& raw) {
        land();
        pollHost(0.0f);
        return receiveNext(raw);
    }

    uint64_t tokenFor(UdpSocket& raw) {
        const Bytes hello = datagram(HELLO, 1, helloBody(PROTOCOL));
        REQUIRE(raw.send(loopback(host.localPort()), hello.data(), hello.size()));
        const Bytes challenge = answer(raw);
        REQUIRE(challenge.size() == 20u);
        return tokenOf(challenge);
    }

    // The caller must answer the Join before the next poll.
    Host::Event joinOf(UdpSocket& raw, uint64_t token) {
        const Bytes proven = datagram(HELLO, token, helloBody(PROTOCOL));
        REQUIRE(raw.send(loopback(host.localPort()), proven.data(), proven.size()));
        land();
        host.update(0.0f);
        Host::Event event;
        do REQUIRE(host.poll(event)); while (event.kind != Host::Event::Kind::Join);
        return event;
    }

    Host::Event joinOf(UdpSocket& raw) { return joinOf(raw, tokenFor(raw)); }
};

void sendChallenge(UdpSocket& from, const Address& at, uint64_t echoed, uint64_t token) {
    Bytes echo(8);
    writeLittleEndian(&echo[0], echoed);
    const Bytes challenge = datagram(CHALLENGE, token, echo);
    REQUIRE(from.send(at, challenge.data(), challenge.size()));
}

bool answersChallenge(UdpSocket& raw, Guest& guest, const Address& at, uint64_t echoed, uint64_t token) {
    sendChallenge(raw, at, echoed, token);
    land();
    // Its clock does not move, so a Hello that carries the token can only be the answer to the Challenge.
    guest.update(0.0f);
    Guest::Event event;
    while (guest.poll(event)) {}
    for (;;) {
        const Bytes answer = receiveNext(raw);
        if (answer.empty()) return false;
        if (answer[3] == HELLO && tokenOf(answer) == token) return true;
    }
}

std::vector<Guest::Event> eventsOf(Guest& guest) {
    land();
    guest.update(0.0f);
    std::vector<Guest::Event> events;
    Guest::Event event;
    while (guest.poll(event)) events.push_back(event);
    return events;
}

struct Relay {
    UdpSocket front;  ///< The guest connects to it.
    UdpSocket back;   ///< The host hears the guest from it.
    Address   host;
    Address   guest;

    std::function<bool(bool up, Bytes& bytes)> carry = [](bool, Bytes&) { return true; };  ///< Whether to carry the bytes, which go up (to the host) or down (to the guest). It may change them.

    explicit Relay(uint16_t hostPort)
        : host(loopback(hostPort))
    {
        REQUIRE(front.open(0));
        REQUIRE(back.open(0));
    }

    Address address() const { return loopback(front.localPort()); }

    void pump() {
        Bytes bytes;
        Address from;
        while (front.receive(bytes, from)) {
            guest = from;
            if (carry(true, bytes)) back.send(host, bytes.data(), bytes.size());
        }
        while (back.receive(bytes, from)) {
            if (guest && carry(false, bytes)) front.send(guest, bytes.data(), bytes.size());
        }
    }
};

struct Two {
    Ends                      ends;
    Guest                     second;
    std::vector<Guest::Event> atSecond;
    PeerId                    first = NO_PEER;
    PeerId                    other = NO_PEER;

    Two() {
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        first = ends.peer;
        REQUIRE(second.connect(loopback(ends.host.localPort()), PROTOCOL, nullptr, 0));
        const auto heardFromSecond = [&] {
            const auto fromSecond = [&](const Host::Event& e) {
                return e.kind == Host::Event::Kind::Payload && e.peer == ends.peer;
            };
            return ends.peer != first && std::any_of(ends.atHost.begin(), ends.atHost.end(), fromSecond);
        };
        WAIT_FOR(ends.frame(FRAME, [&] { pollSecond(FRAME); }) && heardFromSecond());
        other = ends.peer;
    }

    void pollSecond(float seconds) {
        second.update(seconds);
        Guest::Event event;
        while (second.poll(event)) atSecond.push_back(event);
    }

    void frame(float seconds) { ends.frame(seconds, [&] { pollSecond(seconds); }); }

    size_t leavesAtSecond() const {
        const auto leave = [](const Guest::Event& e) { return e.kind == Guest::Event::Kind::Leave; };
        return static_cast<size_t>(std::count_if(atSecond.begin(), atSecond.end(), leave));
    }
};

} // namespace

TEST("a guest joins a host, and each end gets what the other sends") {
    const Bytes up       = {1, 2, 3};
    const Bytes down     = {4, 5, 6, 7};
    const Bytes saidUp   = {8};
    const Bytes saidDown = {9, 9};
    Ends ends;
    ends.connect();
    // The guest has no connection before its Welcome.
    CHECK(!ends.guest.send(up.data(), up.size()));
    WAIT_FOR(ends.frame() && ends.welcomed());
    // The clocks do not move, so what the host hears is the guest's answer to its Welcome, and not a keep-alive.
    WAIT_FOR(ends.frame(0.0f) && ends.joined());

    REQUIRE(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.atHost.front().bytes == SAID_HELLO);
    CHECK(ends.atHost.front().from == loopback(ends.guest.localPort()));
    CHECK(ends.peer != NO_PEER);
    CHECK(ends.atGuest.front().kind == Guest::Event::Kind::Welcome);
    CHECK(ends.atGuest.front().bytes == SAID_WELCOME);

    REQUIRE(ends.guest.say(saidUp.data(), saidUp.size()));
    REQUIRE(ends.guest.send(up.data(), up.size()));
    REQUIRE(ends.host.say(ends.peer, saidDown.data(), saidDown.size()));
    REQUIRE(ends.host.send(ends.peer, down.data(), down.size()));
    WAIT_FOR(ends.frame() && !ends.messagesAtHost().empty() && !ends.messagesAtGuest().empty());
    CHECK(ends.payloadsAtHost() == std::vector<Bytes>{up});
    CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{down});
    // A message is handed on after the payload that came with it.
    const auto lastTwo = [](const auto& events) {
        return std::vector<Bytes>{(events.end() - 2)->bytes, events.back().bytes};
    };
    CHECK(lastTwo(ends.atHost) == (std::vector<Bytes>{up, saidUp}));
    CHECK(lastTwo(ends.atGuest) == (std::vector<Bytes>{down, saidDown}));
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Payload) CHECK(e.peer == ends.peer);
    }
    CHECK(ends.guest.isOpen());
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
}

TEST("a host hands on no Join until its token comes back in time from the same address") {
    Ends ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host = loopback(ends.host.localPort());

    const Bytes hello = datagram(HELLO, 0x1234, helloBody(PROTOCOL));
    REQUIRE(raw.send(host, hello.data(), hello.size()));
    const Bytes challenge = ends.answer(raw);
    CHECK(ends.atHost.empty());
    REQUIRE(challenge.size() == 20u);
    CHECK(Bytes(challenge.begin(), challenge.begin() + 4) == (Bytes{'v', 'n', 1, CHALLENGE}));
    CHECK(readLittleEndian<uint64_t>(&challenge[12]) == 0x1234u);

    // A token belongs to one address, so another one that echoes it proves nothing.
    UdpSocket other;
    REQUIRE(other.open(0));
    const Bytes echo = datagram(HELLO, tokenOf(challenge), helloBody(PROTOCOL));
    REQUIRE(other.send(host, echo.data(), echo.size()));
    CHECK(ends.answer(other).size() == 20u);
    CHECK(ends.atHost.empty());

    // Two windows later it is too old, and its own address is challenged again.
    const float window = static_cast<float>(JoinCookie::WINDOW_SECONDS);
    ends.host.update(2 * window);
    REQUIRE(raw.send(host, echo.data(), echo.size()));
    const Bytes again = ends.answer(raw);
    REQUIRE(again.size() == 20u);
    CHECK(again[3] == CHALLENGE);
    CHECK(tokenOf(again) != tokenOf(challenge));
    CHECK(ends.atHost.empty());

    // One window later it still holds.
    ends.host.update(window);
    const Bytes proven = datagram(HELLO, tokenOf(again), helloBody(PROTOCOL));
    REQUIRE(raw.send(host, proven.data(), proven.size()));
    const Bytes welcome = ends.answer(raw);
    REQUIRE(ends.atHost.size() == 1u);
    CHECK(ends.atHost.front().kind == Host::Event::Kind::Join);
    CHECK(ends.atHost.front().bytes == SAID_HELLO);
    REQUIRE(welcome.size() >= 12u);
    CHECK(welcome[3] == WELCOME);
    CHECK(tokenOf(welcome) == tokenOf(again));
}

TEST("a Hello from an address that has proven nothing costs the host a Challenge and no memory") {
    Ends ends;
    const Bytes hello = datagram(HELLO, 0x1234, helloBody(PROTOCOL));
    Host::Event event;
    // What the host allocates to answer a Hello from an address that has proven nothing.
    const auto costOfHello = [&] {
        UdpSocket raw;
        REQUIRE(raw.open(0));
        REQUIRE(raw.send(loopback(ends.host.localPort()), hello.data(), hello.size()));
        land();
        const uint64_t before = Vkm::Test::allocations();
        ends.host.update(0.0f);
        while (ends.host.poll(event)) {}
        const uint64_t allocated = Vkm::Test::allocations() - before;
        const Bytes answer = receiveNext(raw);
        REQUIRE(answer.size() == 20u);
        CHECK(answer[3] == CHALLENGE);
        return allocated;
    };
    // The first Hello makes the buffers that every later one reuses.
    costOfHello();
    uint64_t allocated = 0;
    for (int i = 0; i < 20; ++i) allocated += costOfHello();
    CHECK(allocated == 0u);
}

TEST("a guest that speaks another protocol or version is refused and logged once") {
    Ends ends;
    ends.connect(loopback(ends.host.localPort()), PROTOCOL + 1);
    WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Refused) > 0);
    CHECK(ends.atGuest.back().refusal == Refusal::Protocol);
    CHECK(ends.atGuest.back().bytes.empty());
    CHECK(!ends.guest.isOpen());
    CHECK(ends.atHost.empty());

    // A later version of the wire is challenged and then refused, in layouts that every version reads.
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host = loopback(ends.host.localPort());
    const Bytes first  = datagram(HELLO, 99, helloBody(PROTOCOL), 2);
    REQUIRE(raw.send(host, first.data(), first.size()));
    const Bytes challenge = ends.answer(raw);
    REQUIRE(challenge.size() == 20u);
    const Bytes proven = datagram(HELLO, tokenOf(challenge), helloBody(PROTOCOL), 2);
    REQUIRE(raw.send(host, proven.data(), proven.size()));
    const Bytes refusal = ends.answer(raw);
    // The byte for another protocol is 1 in every version.
    CHECK(refusal == datagram(REFUSE, tokenOf(challenge), {1}));
    CHECK(ends.atHost.empty());
    CHECK(Vkm::Test::countInLog("Refusing 127.0.0.1:") == 1);
}

TEST("a guest that the application refuses is told why and may ask again") {
    Ends ends;
    ends.admitting = false;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Refused) > 0);
    CHECK(ends.atGuest.back().refusal == Refusal::Host);
    CHECK(ends.atGuest.back().bytes == SAID_NO);
    CHECK(!ends.guest.isOpen());
    CHECK(ends.guest.localPort() == 0u);

    ends.admitting = true;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.welcomed());

    // The byte for the application's own refusal is 2 in every version, and the reason follows it.
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const uint64_t token = ends.tokenFor(raw);
    const Host::Event join = ends.joinOf(raw, token);
    const Bytes why = {'!'};
    ends.host.refuse(join, why.data(), why.size());
    CHECK(ends.answer(raw) == datagram(REFUSE, token, {2, '!'}));
}

TEST("a guest takes a Challenge or a Refuse of any version, and each connect draws a new token") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    REQUIRE(guest.connect(loopback(raw.localPort()), 0x01020304, SAID_HELLO.data(), SAID_HELLO.size()));

    Address from;
    const Bytes hello = receiveNext(raw, &from);
    REQUIRE(hello.size() == 21u);
    CHECK(Bytes(hello.begin(), hello.begin() + 4) == (Bytes{'v', 'n', 1, HELLO}));
    const uint64_t drawn = tokenOf(hello);
    CHECK(drawn != 0u);
    CHECK(Bytes(hello.begin() + 12, hello.end()) == (Bytes{0x04, 0x03, 0x02, 0x01, 'h', 'e', 'l', 'l', 'o'}));

    // A Challenge that echoes another token is ignored. One that echoes the Hello's is answered at once, with the token it brings.
    Bytes echo(8);
    writeLittleEndian(&echo[0], drawn + 1);
    const Bytes wrong = datagram(CHALLENGE, 0x123456, echo, 9);
    REQUIRE(raw.send(from, wrong.data(), wrong.size()));
    writeLittleEndian(&echo[0], drawn);
    const Bytes right = datagram(CHALLENGE, 0xABCDEF, echo, 9);
    REQUIRE(raw.send(from, right.data(), right.size()));
    CHECK(eventsOf(guest).empty());
    const Bytes answer = receiveNext(raw);
    REQUIRE(answer.size() == hello.size());
    CHECK(tokenOf(answer) == 0xABCDEFu);

    // This reason has no name in this version, so it reads as another protocol.
    const Bytes refusal = datagram(REFUSE, 0xABCDEF, {77, 'x'}, 9);
    REQUIRE(raw.send(from, refusal.data(), refusal.size()));
    const std::vector<Guest::Event> events = eventsOf(guest);
    REQUIRE(events.size() == 1u);
    CHECK(events.front().kind == Guest::Event::Kind::Refused);
    CHECK(events.front().refusal == Refusal::Protocol);
    CHECK(events.front().bytes == Bytes{'x'});

    // A forger who saw the first Hello knows nothing about the second.
    REQUIRE(guest.connect(loopback(raw.localPort()), 0x05060708, nullptr, 0));
    const Bytes again = receiveNext(raw);
    REQUIRE(again.size() == 16u);
    CHECK(tokenOf(again) != 0u);
    CHECK(tokenOf(again) != drawn);
    CHECK(Bytes(again.begin() + 12, again.end()) == (Bytes{0x08, 0x07, 0x06, 0x05}));
}

TEST("a forged datagram changes nothing, neither while a guest joins nor after") {
    Ends     ends;
    Relay    relay(ends.host.localPort());
    uint64_t seat   = 0;
    bool     forged = false;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up && bytes[3] == DATA) seat = tokenOf(bytes);
        return true;
    };
    const auto pump = [&] {
        relay.pump();
        if (forged || !relay.guest) return;
        forged = true;
        // This forger knows both addresses but never saw the Hello, so it guesses the token.
        const Bytes challenge = datagram(CHALLENGE, 0x77, Bytes(8, 0x55));
        const Bytes refusal   = datagram(REFUSE, 0x77, {static_cast<uint8_t>(Refusal::Host)});
        relay.front.send(relay.guest, challenge.data(), challenge.size());
        relay.front.send(relay.guest, refusal.data(), refusal.size());
    };
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, pump) && (ends.joined() || ends.count(Guest::Event::Kind::Refused) > 0));
    REQUIRE(ends.joined());
    CHECK(forged);

    // Numbered far ahead, and with a message and a payload. An end that took one would hand these on, and refuse every real datagram and the real first message after it.
    const Bytes lie = {6, 6, 6};
    Vkm::Network::Outbox forger;
    REQUIRE(forger.push(lie.data(), lie.size()));
    Bytes bits;
    Vkm::Network::BitWriter writer(bits, 64);
    forger.write(writer, 8 * 64);
    Bytes body(10, 0);
    writeLittleEndian(&body[0], uint16_t{30000});
    body.insert(body.end(), bits.begin(), bits.end());
    body.push_back(9);

    UdpSocket elsewhere;
    REQUIRE(elsewhere.open(0));
    struct Row {
        const char* name;
        UdpSocket&  from;
        Address     to;
        uint8_t     kind;
        uint64_t    token;
    };
    const Row rows[] = {
        {"to the host, with another token",        relay.back,  relay.host,  DATA,      seat + 1},
        {"to the host, a Challenge",               relay.back,  relay.host,  CHALLENGE, seat},
        {"to the host, a Refuse",                  relay.back,  relay.host,  REFUSE,    seat},
        {"to the host, a Welcome",                 relay.back,  relay.host,  WELCOME,   seat},
        {"to the host, of no known kind",          relay.back,  relay.host,  7,         seat},
        {"to the host, from another address",      elsewhere,   relay.host,  DATA,      seat},
        {"to the guest, with another token",       relay.front, relay.guest, DATA,      seat + 1},
        {"to the guest, a Hello",                  relay.front, relay.guest, HELLO,     seat},
        {"to the guest, of no known kind",         relay.front, relay.guest, 7,         seat},
    };
    const Bytes one = {1};
    size_t sent = 0;
    for (const Row& row : rows) {
        std::printf("  %s\n", row.name);
        const Bytes forgery = datagram(row.kind, row.token, body);
        REQUIRE(row.from.send(row.to, forgery.data(), forgery.size()));
        ends.listen(pump);
        REQUIRE(ends.guest.send(one.data(), one.size()));
        REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
        ends.listen(pump);
        ++sent;
        CHECK(ends.payloadsAtHost() == std::vector<Bytes>(sent, one));
        CHECK(ends.payloadsAtGuest() == std::vector<Bytes>(sent, one));
        CHECK(ends.messagesAtHost().empty());
        CHECK(ends.messagesAtGuest().empty());
    }
    REQUIRE(ends.guest.say(one.data(), one.size()));
    REQUIRE(ends.guest.send(one.data(), one.size()));
    REQUIRE(ends.host.say(ends.peer, one.data(), one.size()));
    REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
    ends.listen(pump);
    CHECK(ends.messagesAtHost() == std::vector<Bytes>{one});
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{one});
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);
}

TEST("a Welcome that is lost is sent again, and the guest is welcomed once") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    int welcomes = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up || bytes[3] != WELCOME) return true;
        return ++welcomes > 1;
    };
    ends.connect(relay.address());
    const Bytes early = {9, 9};
    const auto sendEarly = [&] {
        relay.pump();
        if (ends.peer != NO_PEER) ends.host.send(ends.peer, early.data(), early.size());
    };
    WAIT_FOR(ends.frame(FRAME, sendEarly) && ends.welcomed());
    CHECK(welcomes == 2);
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.atGuest.front().kind == Guest::Event::Kind::Welcome);
    CHECK(ends.atGuest.front().bytes == SAID_WELCOME);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);
}

TEST("whoever ends a connection, the other end hears of it at once, and only once") {
    struct Row {
        const char* name;
        bool        byGuest;    ///< Or by the host.
        bool        everyone;   ///< Whether the second guest's connection ends too.
        bool        guestOpen;  ///< After the end, as is the next one.
        bool        hostOpen;
        void (*end)(Two& two);
    };
    const Row rows[] = {
        {"the guest leaves",         true,  false, false, true,  [](Two& two) { two.ends.guest.leave(); }},
        {"the guest connects again", true,  false, true,  true,  [](Two& two) { two.ends.connect(); }},
        {"the host drops the guest", false, false, false, true,  [](Two& two) { two.ends.host.drop(two.first); }},
        {"the host closes",          false, true,  false, false, [](Two& two) { two.ends.host.close(); }},
        {"the host opens again",     false, true,  false, true,  [](Two& two) { REQUIRE(two.ends.host.open(0, PROTOCOL)); }},
    };
    for (const Row& row : rows) {
        std::printf("  %s\n", row.name);
        Two   two;
        Ends& ends = two.ends;
        const auto leavesOfFirst = [&] {
            return std::count_if(ends.atHost.begin(), ends.atHost.end(), [&](const Host::Event& e) {
                return e.kind == Host::Event::Kind::Leave && e.peer == two.first && e.ending == Ending::Goodbye;
            });
        };
        row.end(two);
        two.frame(FRAME);
        CHECK(leavesOfFirst() == (row.byGuest ? 1 : 0));
        if (!row.byGuest) {
            REQUIRE(ends.count(Guest::Event::Kind::Leave) == 1u);
            CHECK(ends.atGuest.back().ending == Ending::Goodbye);
        }
        CHECK(ends.guest.isOpen() == row.guestOpen);
        CHECK((ends.guest.localPort() != 0u) == row.guestOpen);
        CHECK(ends.host.isOpen() == row.hostOpen);
        CHECK((ends.host.localPort() != 0u) == row.hostOpen);
        CHECK(two.leavesAtSecond() == (row.everyone ? 1u : 0u));
        if (row.everyone) CHECK(two.atSecond.back().ending == Ending::Goodbye);

        // No second Leave follows once the silence passes the time-out.
        for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) two.frame(0.2f);
        CHECK(leavesOfFirst() == (row.byGuest ? 1 : 0));
        CHECK(ends.count(Host::Event::Kind::Leave) == (row.byGuest ? 1u : 0u));
        CHECK(two.leavesAtSecond() == (row.everyone ? 1u : 0u));

        // A guest that comes back gets an id that no guest had.
        if (!row.hostOpen) continue;
        const size_t welcomes = ends.count(Guest::Event::Kind::Welcome);
        ends.connect();
        WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Welcome) > welcomes);
        CHECK(ends.peer != two.first);
        CHECK(ends.peer != two.other);
    }

    // A guest that leaves before it has read its Welcome.
    Ends ends;
    ends.connect();
    ends.frame();
    land();
    ends.pollHost(FRAME);
    REQUIRE(ends.peer != NO_PEER);
    ends.guest.leave();
    land();
    ends.pollHost(FRAME);
    REQUIRE(ends.count(Host::Event::Kind::Leave) == 1u);
    CHECK(ends.atHost.back().peer == ends.peer);
    CHECK(ends.atHost.back().ending == Ending::Goodbye);
}

TEST("silence past the time-out ends a connection at either end, and keep-alives prevent it") {
    // Less than the most silence that one update adds.
    const float step    = 0.2f;
    const int   timeout = updatesPast(TIMEOUT_SECONDS, step);
    // The number of the poll at which an end hands on its first Leave, or zero when there is none by two polls past @p edge.
    const auto leaveAt = [&](const std::function<void()>& poll, const std::function<bool()>& left, int edge) {
        for (int i = 1; i <= edge + 2; ++i) {
            poll();
            if (left()) return i;
        }
        return 0;
    };
    {
        // The guest sends nothing after the host heard it, so the host's count starts there.
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        const float busy = 2 * TIMEOUT_SECONDS;
        ends.host.setTimeout(ends.peer, busy);
        const int edge = updatesPast(busy, step);
        CHECK(leaveAt([&] { ends.pollHost(step); }, [&] { return ends.count(Host::Event::Kind::Leave) > 0; }, edge) == edge);
        CHECK(ends.atHost.back().ending == Ending::Silence);
    }
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        ends.host.setTimeout(ends.peer, 2 * TIMEOUT_SECONDS);
        ends.host.setTimeout(ends.peer, TIMEOUT_SECONDS);
        // The next update would pass the time-out, but it finds a datagram in the socket first. The silence begins again there.
        for (int i = 1; i < timeout; ++i) ends.pollHost(step);
        const Bytes up = {1};
        REQUIRE(ends.guest.send(up.data(), up.size()));
        land();
        ends.pollHost(KEEPALIVE_SECONDS);
        CHECK(ends.payloadsAtHost() == std::vector<Bytes>{up});
        CHECK(leaveAt([&] { ends.pollHost(step); }, [&] { return ends.count(Host::Event::Kind::Leave) > 0; }, timeout) == timeout);
    }
    {
        // The same at the guest.
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 1; i < timeout; ++i) ends.pollGuest(step);
        const Bytes down = {2};
        REQUIRE(ends.host.send(ends.peer, down.data(), down.size()));
        land();
        ends.pollGuest(KEEPALIVE_SECONDS);
        CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{down});
        CHECK(leaveAt([&] { ends.pollGuest(step); }, [&] { return ends.count(Guest::Event::Kind::Leave) > 0; }, timeout) == timeout);
        CHECK(ends.atGuest.back().ending == Ending::Silence);
        CHECK(!ends.guest.isOpen());
        CHECK(ends.guest.localPort() == 0u);
    }
    {
        // No host at all.
        UdpSocket nobody;
        REQUIRE(nobody.open(0));
        Guest guest;
        REQUIRE(guest.connect(loopback(nobody.localPort()), PROTOCOL, nullptr, 0));
        Guest::Event event;
        bool left = false;
        const auto poll = [&] {
            guest.update(step);
            while (guest.poll(event)) {
                left = event.kind == Guest::Event::Kind::Leave && event.ending == Ending::Silence;
            }
        };
        CHECK(leaveAt(poll, [&] { return left; }, timeout) == timeout);
    }
    {
        // The host never answers the Join.
        Ends ends;
        ends.connect();
        Host::Event event;
        size_t joins = 0;
        const auto unanswered = [&] {
            ends.host.update(step);
            while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
            land();
            ends.pollGuest(step);
            land();
        };
        CHECK(leaveAt(unanswered, [&] { return ends.count(Guest::Event::Kind::Leave) > 0; }, timeout) == timeout);
        CHECK(joins > 1u);
        CHECK(ends.atGuest.back().ending == Ending::Silence);
    }
    {
        // Only keep-alives are sent, to two guests. The last one may still be on its way.
        Two   two;
        Ends& ends = two.ends;
        const int frames = updatesPast(4 * TIMEOUT_SECONDS, step);
        for (int i = 0; i < frames; ++i) two.frame(step);
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
        CHECK(two.leavesAtSecond() == 0u);
        CHECK(ends.count(Guest::Event::Kind::Payload) + 1 >= static_cast<size_t>(frames / updatesPast(KEEPALIVE_SECONDS, step)));
        CHECK(ends.payloadsAtGuest().empty());
    }
}

TEST("a guest that its host does not have any more hears so with its next packet, and leaves") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    // The guest stands still, as on a sleeping computer, until the host gives up on it.
    const float step = 0.2f;
    for (int i = updatesPast(TIMEOUT_SECONDS, step); i > 0; --i) ends.pollHost(step);
    REQUIRE(ends.count(Host::Event::Kind::Leave) == 1u);
    CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);

    WAIT_FOR(ends.frame(KEEPALIVE_SECONDS) && ends.count(Guest::Event::Kind::Leave) > 0);
    CHECK(ends.atGuest.back().ending == Ending::Gone);
    CHECK(!ends.guest.isOpen());

    // The host answers a stranger's Data with less than it got, and nothing else of theirs.
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host = loopback(ends.host.localPort());
    const uint64_t token = 42;
    // It acknowledges nothing and carries no messages, so all of its header is 0.
    const Bytes header(11, 0);
    const Bytes data = datagram(DATA, token, header);
    const Bytes cut(data.begin(), data.end() - 2);
    for (const Bytes& other : {cut, datagram(GOODBYE, token, header), datagram(DATA, token, header, 2)}) {
        REQUIRE(raw.send(host, other.data(), other.size()));
        CHECK(ends.answer(raw).empty());
    }
    REQUIRE(raw.send(host, data.data(), data.size()));
    const Bytes answer = ends.answer(raw);
    CHECK(answer == datagram(REFUSE, token, {3}));
    CHECK(answer.size() < data.size());
}

TEST("a frame however long counts as one missed keep-alive") {
    {
        // Both ends stop together, as two in one program do, three times.
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 0; i < 3; ++i) {
            ends.frame(3600.0f);
            ends.listen();
        }
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
    }
    // One end runs on alone. Five updates reach TIMEOUT_SECONDS, and the sixth passes it.
    const auto leaveAt = [](const std::function<void()>& poll, const std::function<bool()>& left) {
        int updates = 0;
        while (updates < 10 && !left()) {
            poll();
            ++updates;
        }
        return updates;
    };
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    CHECK(leaveAt([&] { ends.pollHost(10.0f); }, [&] { return ends.count(Host::Event::Kind::Leave) > 0; }) == 6);

    UdpSocket nobody;
    REQUIRE(nobody.open(0));
    Ends alone;
    alone.connect(loopback(nobody.localPort()));
    CHECK(leaveAt([&] { alone.pollGuest(10.0f); }, [&] { return alone.count(Guest::Event::Kind::Leave) > 0; }) == 6);
}

TEST("an update lets a host read as many datagrams as its backlog, and the next one the rest") {
    Ends ends(BACKLOG);
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host = loopback(ends.host.localPort());
    const Bytes hello  = datagram(HELLO, 1, helloBody(PROTOCOL));
    const Bytes proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));
    const Bytes junk   = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};
    size_t joins = 0;
    Host::Event event;
    const auto read = [&] {
        while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
    };

    // Three quarters of the reads go to datagrams that the host drops.
    const size_t junked = BACKLOG * 3 / 4;
    const size_t room   = BACKLOG - junked;
    const size_t more   = 50;
    for (size_t i = 0; i < junked; ++i) REQUIRE(raw.send(host, junk.data(), junk.size()));
    for (size_t i = 0; i < room + more; ++i) REQUIRE(raw.send(host, proven.data(), proven.size()));
    land();
    ends.host.update(FRAME);
    read();
    read();
    CHECK(joins == room);
    ends.host.update(FRAME);
    read();
    CHECK(joins == room + more);

    // Opening again does not renew the limit.
    spendReads(raw, host, read);
    REQUIRE(ends.host.open(0, PROTOCOL, BACKLOG));
    REQUIRE(raw.send(loopback(ends.host.localPort()), hello.data(), hello.size()));
    land();
    read();
    CHECK(receiveAll(raw) == 0u);
    ends.host.update(FRAME);
    read();
    CHECK(receiveNext(raw).size() == 20u);
}

TEST("an acknowledgement names what was taken and nothing that was refused") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    // The guest repeats its Hello while its Welcomes are held, and each draws the Welcome again.
    int heldWelcomes = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up || bytes[3] != WELCOME || heldWelcomes == 3) return true;
        ++heldWelcomes;
        return false;
    };
    std::vector<uint16_t> refusedAtHost;
    std::vector<uint16_t> refusedAtGuest;
    const Bytes one = {1};
    const auto pump = [&] { relay.pump(); };
    const auto sendEach = [&] {
        relay.pump();
        if (ends.peer != NO_PEER) {
            const uint16_t told = ends.host.nextSequence(ends.peer);
            if (!ends.host.send(ends.peer, one.data(), one.size())) refusedAtHost.push_back(told);
        }
        const uint16_t told = ends.guest.nextSequence();
        if (!ends.guest.send(one.data(), one.size())) refusedAtGuest.push_back(told);
    };
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, sendEach) && ends.payloadsAtHost().size() >= 3u && ends.payloadsAtGuest().size() >= 3u);
    CHECK(heldWelcomes == 3);
    CHECK(!refusedAtHost.empty());
    CHECK(!refusedAtGuest.empty());
    ends.listen(pump);

    // Sends a payload that the guest's next poll hands on, and gives its number.
    const auto handToGuest = [&] {
        const uint16_t sequence = ends.host.nextSequence(ends.peer);
        REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
        land();
        relay.pump();
        land();
        ends.guest.update(0.0f);
        Guest::Event event;
        do REQUIRE(ends.guest.poll(event)); while (event.kind != Guest::Event::Kind::Payload);
        return sequence;
    };
    refusedAtHost.push_back(handToGuest());
    ends.guest.refusePayload();
    const uint16_t takenAtGuest = handToGuest();
    const uint16_t takenAtHost  = ends.guest.nextSequence();
    REQUIRE(ends.guest.send(one.data(), one.size()));
    ends.listen(pump);
    REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
    ends.listen(pump);

    const std::vector<uint16_t> atHost  = acknowledgedIn(ends.atHost);
    const std::vector<uint16_t> atGuest = acknowledgedIn(ends.atGuest);
    CHECK(std::count(atHost.begin(), atHost.end(), takenAtGuest) == 1);
    CHECK(std::count(atGuest.begin(), atGuest.end(), takenAtHost) == 1);
    for (const uint16_t sequence : refusedAtHost) CHECK(std::count(atHost.begin(), atHost.end(), sequence) == 0);
    for (const uint16_t sequence : refusedAtGuest) CHECK(std::count(atGuest.begin(), atGuest.end(), sequence) == 0);
}

TEST("messages between a host and a guest arrive once and in order, though datagrams are lost") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    std::mt19937 random(7);
    std::vector<std::pair<bool, Bytes>> held;
    relay.carry = [&](bool up, Bytes& bytes) {
        const uint32_t roll = random() % 10;
        if (roll < 3) return false;
        if (roll == 3) held.push_back({up, bytes});
        return true;
    };
    const auto pump = [&] {
        relay.pump();
        // What was held goes again later, out of order.
        if (held.size() < 5) return;
        for (const auto& [up, bytes] : held) {
            if (up) relay.back.send(relay.host, bytes.data(), bytes.size());
            else relay.front.send(relay.guest, bytes.data(), bytes.size());
        }
        held.clear();
    };

    std::vector<Bytes> up;
    std::vector<Bytes> down;
    for (uint8_t i = 0; i < 40; ++i) up.push_back(Bytes(1 + i % 7, i));
    for (uint8_t i = 0; i < 40; ++i) down.push_back(Bytes(1 + i % 5, static_cast<uint8_t>(100 + i)));

    ends.connect(relay.address());
    for (size_t i = 0; i < 3; ++i) REQUIRE(ends.guest.say(up[i].data(), up[i].size()));
    size_t saidUp    = 3;
    size_t saidDown  = 0;
    const Bytes tick = {0};
    const auto talk = [&] {
        if (ends.welcomed()) {
            if (saidUp < up.size() && ends.guest.say(up[saidUp].data(), up[saidUp].size())) ++saidUp;
            if (saidDown < down.size() && ends.host.say(
                ends.peer,
                down[saidDown].data(),
                down[saidDown].size()
            )) ++saidDown;
            ends.guest.send(tick.data(), tick.size());
            ends.host.send(ends.peer, tick.data(), tick.size());
        }
        pump();
    };
    WAIT_FOR(
        ends.frame(FRAME, talk) && ends.messagesAtHost().size() == up.size() && ends.messagesAtGuest().size() == down.size()
    );
    // Far more than a datagram holds, all said in one frame.
    for (uint32_t i = 0; i < 1000; ++i) {
        Bytes message(4);
        writeLittleEndian(message.data(), i);
        REQUIRE(ends.guest.say(message.data(), message.size()));
        REQUIRE(ends.host.say(ends.peer, message.data(), message.size()));
        up.push_back(message);
        down.push_back(message);
    }
    saidUp   = up.size();
    saidDown = down.size();
    WAIT_FOR(
        ends.frame(FRAME, talk) && ends.messagesAtHost().size() >= up.size() && ends.messagesAtGuest().size() >= down.size()
    );
    CHECK(ends.messagesAtHost() == up);
    CHECK(ends.messagesAtGuest() == down);
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Message) CHECK(e.peer == ends.peer);
    }
}

TEST("messages fill the room that a payload leaves in its datagram, and the rest wait") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    size_t largest = 0;
    relay.carry = [&](bool, Bytes& bytes) {
        largest = std::max(largest, bytes.size());
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.joined());

    const size_t longest = Vkm::Network::MAX_MESSAGE_BYTES;
    const Bytes  first(longest, 1);
    const Bytes  second(longest, 2);
    const Bytes  third(50, 3);
    for (const Bytes& message : {first, second, third}) {
        REQUIRE(ends.host.say(ends.peer, message.data(), message.size()));
    }
    const Bytes most(MAX_PAYLOAD, 0x33);
    REQUIRE(ends.host.send(ends.peer, most.data(), most.size()));
    WAIT_FOR(ends.frame(FRAME, pump) && !ends.payloadsAtGuest().empty());
    CHECK(largest == UdpSocket::MAX_DATAGRAM);
    CHECK(ends.payloadsAtGuest().front() == most);
    CHECK(ends.messagesAtGuest().empty());

    // Room for the messages' three bytes of header and for two of the longest, each with a byte for its length.
    const Bytes payload(MAX_PAYLOAD + 1 - 3 - 2 * (1 + longest), 0x33);
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    WAIT_FOR(ends.frame(FRAME, pump) && ends.payloadsAtGuest().size() == 2u);
    CHECK(ends.payloadsAtGuest().back() == payload);
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{first, second});

    REQUIRE(ends.host.send(ends.peer, nullptr, 0));
    WAIT_FOR(ends.frame(FRAME, pump) && ends.messagesAtGuest().size() == 3u);
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{first, second, third});
}

TEST("a datagram that is cut short or damaged hands on nothing past that place") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    const Bytes* instead = nullptr;  // What takes the place of the messages and the payload.
    relay.carry = [&](bool up, Bytes& bytes) {
        if (!instead || !up || bytes[3] != DATA) return true;
        bytes.resize(22);
        bytes.insert(bytes.end(), instead->begin(), instead->end());
        return true;
    };
    const auto pump = [&] { relay.pump(); };
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, pump) && ends.joined());

    struct Row {
        const char* name;
        Bytes       bytes;
        size_t      handedOn;
    };
    // The first byte's lowest bit says that messages follow, and the rest of the three gives the first one's number and how many there are.
    const Row rows[] = {
        {"the end",                                         {},                                                               0},
        {"the end where messages follow",                   {0x01},                                                           0},
        {"a message of zero bytes",                         {0x03, 0x00, 0x02, 0x00},                                         0},
        {"zero messages",                                   {0x03, 0x00, 0x00},                                               0},
        {"a whole message and the end inside a second one", {0x03, 0x00, 0x04, 0x04, 'a', 'b', 'c', 'd', 0x04, 'e', 'f', 'g'}, 1},
    };
    const Bytes payload = {5, 5, 5};
    for (const Row& row : rows) {
        std::printf("  %s\n", row.name);
        const size_t before = ends.atHost.size();
        instead = &row.bytes;
        REQUIRE(ends.guest.send(payload.data(), payload.size()));
        ends.listen(pump);
        CHECK(ends.atHost.size() == before + row.handedOn);
        // Cut to its header, a datagram is dropped before its messages are read. Only the first one that does not decode is logged.
        CHECK(Vkm::Test::countInLog("did not decode") == (row.bytes.empty() ? 0 : 1));
    }
    CHECK(ends.messagesAtHost() == (std::vector<Bytes>{{'a', 'b', 'c', 'd'}}));

    instead = nullptr;
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    ends.listen(pump);
    CHECK(ends.payloadsAtHost() == std::vector<Bytes>{payload});

    // The next conversation logs it again.
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, pump) && ends.count(Guest::Event::Kind::Welcome) == 2u);
    instead = &rows[1].bytes;
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    ends.listen(pump);
    CHECK(Vkm::Test::countInLog("did not decode") == 2);
}

TEST("once a connection runs, sending and polling allocate no memory") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());

    // Queueing a message allocates, so all are queued before the count starts.
    const Bytes  up(40, 1);
    const Bytes  down(900, 2);
    const Bytes said = {3};
    Host::Event  atHost;
    Guest::Event atGuest;
    uint64_t allocated = 0;
    size_t messages    = 0;
    const auto frame = [&] {
        REQUIRE(ends.guest.say(said.data(), said.size()));
        REQUIRE(ends.host.say(ends.peer, said.data(), said.size()));
        const uint64_t before = Vkm::Test::allocations();
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        ends.host.update(FRAME);
        while (ends.host.poll(atHost)) messages += atHost.kind == Host::Event::Kind::Message ? 1u : 0u;
        ends.guest.update(FRAME);
        while (ends.guest.poll(atGuest)) messages += atGuest.kind == Guest::Event::Kind::Message ? 1u : 0u;
        allocated += Vkm::Test::allocations() - before;
    };
    // Hands on what the frames have left in the sockets. Nothing here is counted.
    const auto takeRest = [&] {
        land();
        ends.host.update(0.0f);
        while (ends.host.poll(atHost)) messages += atHost.kind == Host::Event::Kind::Message ? 1u : 0u;
        ends.guest.update(0.0f);
        while (ends.guest.poll(atGuest)) messages += atGuest.kind == Guest::Event::Kind::Message ? 1u : 0u;
    };
    // Until each end's list of sent packets is as long as it gets.
    const size_t warm = 100;
    for (size_t i = 0; i < warm; ++i) frame();
    takeRest();
    REQUIRE(messages == 2 * warm);

    allocated = 0;
    messages  = 0;
    const size_t frames = 100;
    for (size_t i = 0; i < frames; ++i) frame();
    CHECK(allocated == 0u);
    takeRest();
    CHECK(messages == 2 * frames);
}

TEST("an end refuses what it cannot send, and sends nothing of it") {
    // One byte too many, and two, where the room left for messages would wrap around.
    const Bytes onePast(MAX_PAYLOAD + 1, 7);
    const Bytes twoPast(MAX_PAYLOAD + 2, 7);
    Ends      ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Host::Event join = ends.joinOf(raw);
    CHECK(ends.host.admit(join, onePast.data(), onePast.size()) == NO_PEER);
    ends.host.refuse(join, onePast.data(), onePast.size());
    CHECK(Vkm::Test::countInLog("Refusing 1178 bytes to send") == 1);
    CHECK(receiveAll(raw) == 0u);
    // Both calls left the Join unanswered.
    ends.host.refuse(join, SAID_NO.data(), SAID_NO.size());
    const Bytes refusal = receiveNext(raw);
    REQUIRE(refusal.size() == 13u + SAID_NO.size());
    CHECK(refusal[3] == REFUSE);
    CHECK(Bytes(refusal.begin() + 13, refusal.end()) == SAID_NO);

    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    const uint16_t hostNext  = ends.host.nextSequence(ends.peer);
    const uint16_t guestNext = ends.guest.nextSequence();
    CHECK(!ends.host.send(ends.peer, onePast.data(), onePast.size()));
    CHECK(!ends.host.send(ends.peer, twoPast.data(), twoPast.size()));
    CHECK(!ends.guest.send(onePast.data(), onePast.size()));
    CHECK(ends.host.nextSequence(ends.peer) == hostNext);
    CHECK(ends.guest.nextSequence() == guestNext);
    Guest other;
    CHECK(!other.connect(loopback(ends.host.localPort()), PROTOCOL, twoPast.data(), twoPast.size()));
    CHECK(!other.isOpen());
    ends.listen();
    CHECK(ends.payloadsAtHost().empty());
    CHECK(ends.payloadsAtGuest().empty());
    CHECK(Vkm::Test::countInLog("Refusing 1178 bytes to send") == 2);
    CHECK(Vkm::Test::countInLog("Refusing 1179 bytes to send") == 1);

    // Each connect logs once more.
    ends.guest.leave();
    ends.connect();
    WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Welcome) == 2u);
    CHECK(!ends.guest.send(onePast.data(), onePast.size()));
    CHECK(Vkm::Test::countInLog("Refusing 1178 bytes to send") == 3);

    const Bytes one = {1};
    const Bytes tooLong(Vkm::Network::MAX_MESSAGE_BYTES + 1, 7);
    CHECK(!ends.guest.say(one.data(), 0));
    CHECK(!ends.host.say(ends.peer, one.data(), 0));
    CHECK(!ends.guest.say(tooLong.data(), tooLong.size()));
    CHECK(!ends.host.say(ends.peer, tooLong.data(), tooLong.size()));
    // As many as can wait, and then one more.
    for (size_t i = 0; i < 32767; ++i) {
        REQUIRE(ends.guest.say(one.data(), one.size()));
        REQUIRE(ends.host.say(ends.peer, one.data(), one.size()));
    }
    CHECK(!ends.guest.say(one.data(), one.size()));
    CHECK(!ends.host.say(ends.peer, one.data(), one.size()));
}

TEST("a message in a datagram that comes too late is still handed on, but its payload is not") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    Bytes held;
    bool holding = false;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (!holding || !up || bytes[3] != DATA) return true;
        held    = bytes;
        holding = false;
        return false;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.joined());

    // The first datagram carries the message and is held back. The second is full, so it has no room for the message, and it arrives first.
    const Bytes said  = {8};
    const Bytes small = {1};
    const Bytes most(MAX_PAYLOAD, 2);
    holding = true;
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.send(small.data(), small.size()));
    WAIT_FOR(ends.frame(FRAME, pump) && !held.empty());
    REQUIRE(ends.guest.send(most.data(), most.size()));
    WAIT_FOR(ends.frame(FRAME, pump) && !ends.payloadsAtHost().empty());
    CHECK(ends.messagesAtHost().empty());

    // The clocks do not move, so no later packet carries the message.
    relay.back.send(relay.host, held.data(), held.size());
    WAIT_FOR(ends.frame(0.0f, pump) && !ends.messagesAtHost().empty());
    CHECK(ends.messagesAtHost() == std::vector<Bytes>{said});
    CHECK(ends.payloadsAtHost() == std::vector<Bytes>{most});
}

TEST("a datagram without the library's tag or shorter than its kind needs is dropped") {
    Host host;
    REQUIRE(host.open(0, PROTOCOL));
    UdpSocket raw;
    REQUIRE(raw.open(0));
    // A whole Hello except for its first byte.
    Bytes untagged = datagram(HELLO, 1, helloBody(PROTOCOL));
    untagged[0] = 'x';
    const Bytes shortHello = datagram(HELLO, 1);
    for (const Bytes& sent : {untagged, shortHello}) {
        REQUIRE(raw.send(loopback(host.localPort()), sent.data(), sent.size()));
    }
    land();
    host.update(0.0f);
    Host::Event event;
    CHECK(!host.poll(event));
    CHECK(receiveAll(raw) == 0u);

    Guest guest;
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    Address     at;
    const Bytes hello = receiveNext(raw, &at);
    REQUIRE(!hello.empty());
    // This Data leaves a copy of the guest's token in the buffer, where the missing bytes of a short datagram would be read.
    Bytes echo(8);
    writeLittleEndian(&echo[0], tokenOf(hello));
    const Bytes stale          = datagram(DATA, 0, echo);
    const Bytes shortChallenge = datagram(CHALLENGE, 0x6666);
    const Bytes shortRefuse    = datagram(REFUSE, tokenOf(hello));
    // A whole Challenge that echoes the token, except for its first byte.
    Bytes untaggedChallenge = datagram(CHALLENGE, 0x6666, echo);
    untaggedChallenge[0] = 'x';
    for (const Bytes& sent : {stale, shortChallenge, stale, shortRefuse, untaggedChallenge}) {
        REQUIRE(raw.send(at, sent.data(), sent.size()));
    }
    CHECK(eventsOf(guest).empty());
    CHECK(guest.isOpen());
    CHECK(receiveAll(raw) == 0u);
}

TEST("once an end has given up a peer, it hands on nothing more from it") {
    const std::vector<Bytes> said = {{3}, {5}};
    const Bytes payload = {4};
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        REQUIRE(ends.guest.say(said[0].data(), said[0].size()));
        REQUIRE(ends.guest.send(payload.data(), payload.size()));
        land();
        ends.host.update(0.0f);
        Host::Event event;
        do REQUIRE(ends.host.poll(event)); while (event.bytes != payload);
        ends.host.close();
        CHECK(!ends.host.poll(event));
    }
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        REQUIRE(ends.host.say(ends.peer, said[0].data(), said[0].size()));
        REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
        land();
        ends.guest.update(0.0f);
        Guest::Event event;
        do REQUIRE(ends.guest.poll(event)); while (event.bytes != payload);
        ends.guest.leave();
        CHECK(!ends.guest.poll(event));
    }
    // What the host hands on once it drops a guest at the first guest's payload.
    const auto handedOnAfterDropOf = [&](PeerId Two::* dropped) {
        Two   two;
        Ends& ends = two.ends;
        for (const Bytes& message : said) REQUIRE(ends.guest.say(message.data(), message.size()));
        REQUIRE(ends.guest.send(payload.data(), payload.size()));
        land();
        ends.host.update(0.0f);
        Host::Event event;
        do REQUIRE(ends.host.poll(event)); while (event.bytes != payload);
        ends.host.drop(two.*dropped);
        std::vector<Bytes> after;
        while (ends.host.poll(event)) {
            CHECK(event.peer == two.first);
            after.push_back(event.bytes);
        }
        return after;
    };
    CHECK(handedOnAfterDropOf(&Two::first).empty());
    CHECK(handedOnAfterDropOf(&Two::other) == said);
}

TEST("a guest that connects to another of its host's addresses joins at the one that answers") {
    Ends ends;
    // A host bound to every address may answer a datagram sent to 127.0.0.2 from 127.0.0.1.
    ends.connect(Address{0x7F000002u, ends.host.localPort()});
    WAIT_FOR(ends.frame() && ends.welcomed());
    const Bytes up = {1};
    WAIT_FOR(ends.frame(FRAME, [&] { ends.guest.send(up.data(), up.size()); }) && !ends.payloadsAtHost().empty());

    // The guest connects to one socket and is challenged from another, where its next Hello goes.
    UdpSocket named;
    UdpSocket answering;
    REQUIRE(named.open(0));
    REQUIRE(answering.open(0));
    Guest guest;
    REQUIRE(guest.connect(loopback(named.localPort()), PROTOCOL, nullptr, 0));
    Address     at;
    const Bytes hello = receiveNext(named, &at);
    REQUIRE(hello.size() >= 12u);
    CHECK(answersChallenge(answering, guest, at, tokenOf(hello), 0x2222));
}

TEST("with asserts off, a call that breaks the rules of a host or a guest is refused and logs why") {
    if (Vkm::Log::ASSERTS) Vkm::Test::skip("the library's asserts are on in this build");
    // Whether the call logged its reason once, at Error.
    const auto saysWhy = [](const char* why, const std::function<void()>& call) {
        const char* failed = "[ERROR] VKM ASSERT Failed!";
        const int   lines  = Vkm::Test::countInLog(failed);
        const int   whys   = Vkm::Test::countInLog(why);
        call();
        return Vkm::Test::countInLog(failed) == lines + 1 && Vkm::Test::countInLog(why) == whys + 1;
    };

    Host host;
    REQUIRE(host.open(0, PROTOCOL));
    const Bytes one = {1};
    // The line starts with the call's own name.
    const auto stranger = [](const std::string& call) {
        return call + "() names one of this host's peers, not 42";
    };
    CHECK(saysWhy(stranger("send").c_str(), [&] { CHECK(!host.send(42, one.data(), one.size())); }));
    CHECK(saysWhy(stranger("say").c_str(), [&] { CHECK(!host.say(42, one.data(), one.size())); }));
    CHECK(saysWhy(stranger("drop").c_str(), [&] { host.drop(42); }));
    CHECK(saysWhy(stranger("setTimeout").c_str(), [&] { host.setTimeout(42, 1.0f); }));
    CHECK(saysWhy(stranger("nextSequence").c_str(), [&] { CHECK(host.nextSequence(42) == 0u); }));
    CHECK(saysWhy(stranger("link").c_str(), [&] { CHECK(host.link(42).roundTrip == 0.0f); }));
    // The Join is checked before the size of the bytes.
    for (const Bytes& bytes : {one, Bytes(MAX_PAYLOAD + 1, 7)}) {
        CHECK(saysWhy("a guest is admitted from the Join", [&] {
            CHECK(host.admit(Host::Event{}, bytes.data(), bytes.size()) == NO_PEER);
        }));
        CHECK(saysWhy("a guest is refused from the Join", [&] {
            host.refuse(Host::Event{}, bytes.data(), bytes.size());
        }));
    }
    const uint16_t port = host.localPort();
    CHECK(saysWhy("a host has room for at least one", [&] { CHECK(!host.open(0, PROTOCOL, 0)); }));
    CHECK(host.localPort() == port);
    CHECK(host.isOpen());
    CHECK(Vkm::Test::countInLog("A UDP send") == 0);

    Guest guest;
    CHECK(saysWhy("a guest refuses the payload", [&] { guest.refusePayload(); }));
    CHECK(guest.nextSequence() == 0u);
    CHECK(saysWhy("a guest has room for at least one", [&] {
        CHECK(!guest.connect(loopback(port), PROTOCOL, nullptr, 0, 0));
    }));
    CHECK(!guest.isOpen());

    // Runs a step and then answers the Join. The answer gives no seat and sends nothing.
    const auto answeredAfter = [](const std::function<void(Ends&, const Host::Event&)>& step, size_t sent) {
        Ends      ends;
        UdpSocket raw;
        REQUIRE(raw.open(0));
        const Host::Event join = ends.joinOf(raw);
        step(ends, join);
        const PeerId seat = ends.host.admit(join, nullptr, 0);
        ends.host.refuse(join, nullptr, 0);
        return seat == NO_PEER && receiveAll(raw) == sent;
    };
    CHECK(answeredAfter([](Ends& ends, const Host::Event&) { ends.host.update(0.0f); }, 0));
    // A refused update does nothing, so the Join can still be answered after it.
    CHECK(!answeredAfter([](Ends& ends, const Host::Event&) { ends.host.update(-1.0f); }, 0));
    CHECK(answeredAfter([](Ends& ends, const Host::Event&) {
        Host::Event event;
        static_cast<void>(ends.host.poll(event));
    }, 0));
    CHECK(answeredAfter([](Ends& ends, const Host::Event&) { ends.host.close(); }, 0));
    CHECK(answeredAfter([](Ends& ends, const Host::Event&) { REQUIRE(ends.host.open(0, PROTOCOL)); }, 0));
    CHECK(answeredAfter([](Ends& ends, const Host::Event& join) {
        REQUIRE(ends.host.admit(join, nullptr, 0) != NO_PEER);
    }, 1));
    CHECK(answeredAfter([](Ends& ends, const Host::Event& join) { ends.host.refuse(join, nullptr, 0); }, 1));

    // The application made this event itself. Only the real Join is answered.
    {
        Ends      ends;
        UdpSocket raw;
        REQUIRE(raw.open(0));
        const Host::Event join = ends.joinOf(raw);
        Host::Event made = join;
        made.from = loopback(1);
        CHECK(ends.host.admit(made, nullptr, 0) == NO_PEER);
        ends.host.refuse(made, nullptr, 0);
        CHECK(ends.host.admit(join, nullptr, 0) != NO_PEER);
        const Bytes welcome = receiveNext(raw);
        REQUIRE(welcome.size() >= 12u);
        CHECK(welcome[3] == WELCOME);
    }

    // The last poll handed on no payload, so a refusal takes nothing back.
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    const uint16_t taken = ends.host.nextSequence(ends.peer);
    REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
    WAIT_FOR(ends.frame() && !ends.payloadsAtGuest().empty());
    ends.guest.refusePayload();
    REQUIRE(ends.guest.send(one.data(), one.size()));
    WAIT_FOR(ends.frame() && !ends.payloadsAtHost().empty());
    const std::vector<uint16_t> acknowledged = acknowledgedIn(ends.atHost);
    CHECK(std::find(acknowledged.begin(), acknowledged.end(), taken) != acknowledged.end());

    // A refused time-out leaves the earlier one in place.
    const float nan      = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const float under    = std::nextafter(Vkm::Network::TIMEOUT_SECONDS, 0.0f);
    const float busy = 2 * TIMEOUT_SECONDS;
    ends.host.setTimeout(ends.peer, busy);
    for (const float seconds : {0.0f, -1.0f, under, infinity, nan}) {
        CHECK(saysWhy("a peer is allowed a finite TIMEOUT_SECONDS or more", [&] {
            ends.host.setTimeout(ends.peer, seconds);
        }));
    }
    // The guest is silent from the update that took its payload.
    int leftAt = 0;
    for (int i = 1; i <= updatesPast(busy, 0.2f) + 2 && leftAt == 0; ++i) {
        ends.pollHost(0.2f);
        if (ends.count(Host::Event::Kind::Leave) > 0) leftAt = i;
    }
    CHECK(leftAt == updatesPast(busy, 0.2f));
    CHECK(saysWhy("say() names one of this host's peers", [&] { CHECK(!ends.host.say(ends.peer, one.data(), one.size())); }));

    // A refused update adds no silence, so each end gives up on the other at the same update as without it.
    const auto updatesToLeave = [&](bool atHost) {
        Ends still;
        still.connect();
        WAIT_FOR(still.frame() && still.joined());
        // Each end takes a payload with its clock still, so its silence starts there.
        const Bytes tick = {1};
        REQUIRE(still.guest.send(tick.data(), tick.size()));
        REQUIRE(still.host.send(still.peer, tick.data(), tick.size()));
        still.frame(0.0f);
        REQUIRE(!still.payloadsAtHost().empty());
        REQUIRE(!still.payloadsAtGuest().empty());
        for (const float time : {-1.0f, -infinity, infinity, nan}) {
            for (int i = 0; i < 40; ++i) still.frame(time);
        }
        const auto left = [&] {
            return still.count(Host::Event::Kind::Leave) + still.count(Guest::Event::Kind::Leave) > 0;
        };
        int updates = 0;
        while (updates <= updatesPast(TIMEOUT_SECONDS, KEEPALIVE_SECONDS) && !left()) {
            if (atHost) still.pollHost(KEEPALIVE_SECONDS);
            else        still.pollGuest(KEEPALIVE_SECONDS);
            ++updates;
        }
        return updates;
    };
    const int atHost  = updatesToLeave(true);
    const int atGuest = updatesToLeave(false);
    CHECK(atHost == updatesPast(TIMEOUT_SECONDS, KEEPALIVE_SECONDS));
    CHECK(atGuest == updatesPast(TIMEOUT_SECONDS, KEEPALIVE_SECONDS));

    // It does not move the join token's clock either.
    Ends      tokens;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    for (const float time : {-1.0f, -infinity, infinity, nan}) {
        CHECK(saysWhy("a host moves on by a finite time", [&] { tokens.host.update(time); }));
    }
    const uint64_t token = tokens.tokenFor(raw);
    tokens.host.update(static_cast<float>(2 * JoinCookie::WINDOW_SECONDS));
    const Bytes stale = datagram(HELLO, token, helloBody(PROTOCOL));
    REQUIRE(raw.send(loopback(tokens.host.localPort()), stale.data(), stale.size()));
    const Bytes again = tokens.answer(raw);
    REQUIRE(again.size() == 20u);
    CHECK(again[3] == CHALLENGE);

    // Nor does it renew the host's limit on reads, so a Hello waits for a valid update.
    {
        Ends          reading(BACKLOG);
        Host::Event   event;
        const Address hostAt = loopback(reading.host.localPort());
        reading.host.update(0.0f);
        spendReads(raw, hostAt, [&] { while (reading.host.poll(event)) {} });
        reading.host.update(-1.0f);
        const Bytes hello = datagram(HELLO, 1, helloBody(PROTOCOL));
        REQUIRE(raw.send(hostAt, hello.data(), hello.size()));
        land();
        while (reading.host.poll(event)) {}
        CHECK(receiveAll(raw) == 0u);
        reading.host.update(0.0f);
        while (reading.host.poll(event)) {}
        CHECK(receiveNext(raw).size() == 20u);
    }

    // Nor the guest's, so a Challenge waits for a valid update.
    UdpSocket    peer;
    Guest        spent;
    Guest::Event event;
    Address      at;
    REQUIRE(peer.open(0));
    REQUIRE(spent.connect(loopback(peer.localPort()), PROTOCOL, nullptr, 0, BACKLOG));
    const Bytes hello = receiveNext(peer, &at);
    REQUIRE(hello.size() >= 12u);
    spent.update(0.0f);
    spendReads(peer, at, [&] { while (spent.poll(event)) {} });
    CHECK(saysWhy("a guest moves on by a finite time", [&] { spent.update(-1.0f); }));
    sendChallenge(peer, at, tokenOf(hello), 0x5555);
    land();
    while (spent.poll(event)) {}
    CHECK(receiveAll(peer) == 0u);
    spent.update(0.0f);
    while (spent.poll(event)) {}
    const Bytes answer = receiveNext(peer);
    REQUIRE(answer.size() >= 12u);
    CHECK(tokenOf(answer) == 0x5555u);

    // Nor does it move the time to the guest's next Hello.
    UdpSocket    hearing;
    Guest        saying;
    Guest::Event said;
    REQUIRE(hearing.open(0));
    REQUIRE(saying.connect(loopback(hearing.localPort()), PROTOCOL, nullptr, 0));
    REQUIRE(receiveNext(hearing).size() >= 12u);
    for (const float time : {-1.0f, -infinity, infinity, nan}) saying.update(time);
    saying.update(Guest::HELLO_SECONDS);
    while (saying.poll(said)) {}
    CHECK(receiveNext(hearing).size() >= 12u);
}

TEST("a host keeps its guests apart in what they say, what they get and when they leave") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    Bytes held;
    bool holding = false;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (!holding || !up || bytes[3] != DATA) return true;
        held    = bytes;
        holding = false;
        return false;
    };
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, [&] { relay.pump(); }) && ends.joined());
    const PeerId first = ends.peer;

    // The second guest is polled between the host and the first guest.
    Guest second;
    std::vector<Guest::Event> atSecond;
    bool polling = true;
    const auto between = [&] {
        relay.pump();
        if (!polling) return;
        second.update(FRAME);
        Guest::Event event;
        while (second.poll(event)) atSecond.push_back(event);
    };
    const auto heard = [&](PeerId peer) {
        return std::any_of(ends.atHost.begin(), ends.atHost.end(), [&](const Host::Event& e) {
            return e.kind == Host::Event::Kind::Payload && e.peer == peer;
        });
    };
    REQUIRE(second.connect(loopback(ends.host.localPort()), PROTOCOL, nullptr, 0));
    WAIT_FOR(ends.frame(FRAME, between) && ends.peer != first && heard(ends.peer));
    const PeerId other = ends.peer;

    const Bytes one = {1};
    const Bytes two = {2};
    REQUIRE(ends.guest.say(one.data(), one.size()));
    REQUIRE(second.say(two.data(), two.size()));
    REQUIRE(ends.guest.send(one.data(), one.size()));
    REQUIRE(second.send(two.data(), two.size()));
    WAIT_FOR(ends.frame(FRAME, between) && ends.payloadsAtHost().size() == 2u && ends.messagesAtHost().size() == 2u);
    for (const auto& e : ends.atHost) {
        if (e.bytes == one) CHECK(e.peer == first);
        if (e.bytes == two) CHECK(e.peer == other);
    }

    const Bytes three = {3};
    const Bytes four  = {4};
    REQUIRE(ends.host.send(first, three.data(), three.size()));
    REQUIRE(ends.host.say(other, four.data(), four.size()));
    REQUIRE(ends.host.send(other, four.data(), four.size()));
    const auto bothHeard = [&] {
        return !ends.payloadsAtGuest().empty() && !bytesOf(atSecond, Guest::Event::Kind::Message).empty();
    };
    WAIT_FOR(ends.frame(FRAME, between) && bothHeard());
    CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{three});
    CHECK(ends.messagesAtGuest().empty());
    CHECK(bytesOf(atSecond, Guest::Event::Kind::Payload) == std::vector<Bytes>{four});
    CHECK(bytesOf(atSecond, Guest::Event::Kind::Message) == std::vector<Bytes>{four});

    // A datagram of the first guest arrives right after one of the second. Its message must still count as the first guest's.
    const Bytes late = {5};
    const Bytes most(MAX_PAYLOAD, 6);
    holding = true;
    REQUIRE(ends.guest.say(late.data(), late.size()));
    REQUIRE(ends.guest.send(one.data(), one.size()));
    WAIT_FOR(ends.frame(FRAME, between) && !held.empty());
    REQUIRE(ends.guest.send(most.data(), most.size()));
    WAIT_FOR(ends.frame(FRAME, between) && ends.payloadsAtHost().back() == most);
    REQUIRE(second.send(two.data(), two.size()));
    REQUIRE(relay.back.send(relay.host, held.data(), held.size()));
    WAIT_FOR(ends.frame(FRAME, between) && ends.messagesAtHost().size() == 3u);
    for (const auto& e : ends.atHost) {
        if (e.bytes == late) CHECK(e.peer == first);
    }

    polling = false;
    ends.atHost.clear();
    for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.frame(0.2f, between);
    REQUIRE(ends.count(Host::Event::Kind::Leave) == 1u);
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Leave) CHECK(e.peer == other);
    }

    polling = true;
    REQUIRE(second.connect(loopback(ends.host.localPort()), PROTOCOL, nullptr, 0));
    const auto seatedAgain = [&] { return ends.peer != first && ends.peer != other && heard(ends.peer); };
    WAIT_FOR(ends.frame(FRAME, between) && seatedAgain());
    const PeerId third = ends.peer;
    second.leave();
    ends.atHost.clear();
    const Bytes seven = {7};
    const auto send = [&] {
        ends.guest.send(seven.data(), seven.size());
        between();
    };
    WAIT_FOR(ends.frame(FRAME, send) && ends.count(Host::Event::Kind::Leave) == 1u && !ends.payloadsAtHost().empty());
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Leave) CHECK(e.peer == third);
        if (e.kind == Host::Event::Kind::Payload) CHECK(e.peer == first);
    }
}

TEST("each end's link times the round trip and counts the packets that were lost") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    // A packet counts as missed once a later one is carried.
    struct Way {
        size_t data    = 0;  ///< Since the losses began.
        size_t carried = 0;
        size_t lost    = 0;  ///< Since the last one that was carried.
        size_t missed  = 0;
    };
    Way  upward;
    Way  downward;
    bool losing = false;
    relay.carry = [&](bool up, Bytes& bytes) {
        Way& way = up ? upward : downward;
        if (losing && bytes[3] == DATA) {
            ++way.data;
            // Every fourth, and one run that is wider than the 32 packets a header remembers.
            if (way.data % 4 == 0 || (way.data > 40 && way.data < 80)) {
                ++way.lost;
                return false;
            }
        }
        if (bytes[3] == WELCOME || bytes[3] == DATA) {
            ++way.carried;
            way.missed += std::exchange(way.lost, 0);
        }
        return true;
    };
    const auto pump = [&] { relay.pump(); };
    const Vkm::Network::Link none = ends.guest.link();
    CHECK(none.packetsTaken == 0u);
    CHECK(none.packetsMissed == 0u);
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, pump) && ends.welcomed());
    // The Welcome acknowledges nothing, and the host has not yet heard the answer to it.
    for (const Vkm::Network::Link& link : {none, ends.host.link(ends.peer), ends.guest.link()}) {
        CHECK(link.roundTrip == 0.0f);
        CHECK(link.roundTripVariation == 0.0f);
    }
    WAIT_FOR(ends.frame(FRAME, pump) && ends.joined());

    // The guest's round trip is the one update between its send and the poll that hears the host's answer.
    const Bytes tick = {1};
    const auto trip = [&](float seconds) {
        REQUIRE(ends.guest.send(tick.data(), tick.size()));
        ends.guest.update(seconds);
        ends.listen(pump);
        REQUIRE(ends.host.send(ends.peer, tick.data(), tick.size()));
        ends.listen(pump);
    };
    trip(0.1f);
    CHECK_NEAR(ends.guest.link().roundTrip, 0.1f, 1e-6f);
    CHECK_NEAR(ends.guest.link().roundTripVariation, 0.05f, 1e-6f);
    // It follows each new one.
    trip(0.3f);
    CHECK(ends.guest.link().roundTrip > 0.1f);
    CHECK(ends.guest.link().roundTrip < 0.3f);

    losing = true;
    for (int i = 0; i < 100; ++i) {
        ends.guest.send(tick.data(), tick.size());
        ends.host.send(ends.peer, tick.data(), tick.size());
        ends.frame(FRAME, pump);
    }
    ends.listen(pump);
    for (const Vkm::Network::Link& link : {ends.host.link(ends.peer), ends.guest.link()}) {
        CHECK(link.roundTrip > 0.0f);
        CHECK(link.roundTrip > link.roundTripVariation);
    }
    CHECK(upward.missed > 40u);
    CHECK(downward.missed > 40u);
    CHECK(ends.host.link(ends.peer).packetsTaken == upward.carried);
    CHECK(ends.host.link(ends.peer).packetsMissed == upward.missed);
    CHECK(ends.guest.link().packetsTaken == downward.carried);
    CHECK(ends.guest.link().packetsMissed == downward.missed);
}

TEST("an end that is destroyed says goodbye to the other") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    {
        Guest guest;
        REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
        REQUIRE(!receiveNext(raw).empty());
    }
    const Bytes fromGuest = receiveNext(raw);
    REQUIRE(fromGuest.size() >= 12u);
    CHECK(fromGuest[3] == GOODBYE);

    {
        Ends ends;
        const Bytes proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));
        REQUIRE(raw.send(loopback(ends.host.localPort()), proven.data(), proven.size()));
        const Bytes welcome = ends.answer(raw);
        REQUIRE(welcome.size() >= 12u);
        CHECK(welcome[3] == WELCOME);
    }
    const Bytes fromHost = receiveNext(raw);
    REQUIRE(fromHost.size() >= 12u);
    CHECK(fromHost[3] == GOODBYE);
}

TEST("a Hello or a Refuse with more than MAX_PAYLOAD bytes is dropped") {
    {
        Ends      ends;
        UdpSocket raw;
        REQUIRE(raw.open(0));
        const uint64_t token = ends.tokenFor(raw);
        std::vector<size_t> joins;
        Host::Event event;
        for (const size_t size : {MAX_PAYLOAD + 1, MAX_PAYLOAD}) {
            const Bytes hello = datagram(HELLO, token, helloBody(PROTOCOL, Bytes(size, 7)));
            REQUIRE(raw.send(loopback(ends.host.localPort()), hello.data(), hello.size()));
            land();
            ends.host.update(0.0f);
            while (ends.host.poll(event)) {
                if (event.kind == Host::Event::Kind::Join) joins.push_back(event.bytes.size());
            }
        }
        CHECK(joins == std::vector<size_t>{MAX_PAYLOAD});
    }
    {
        UdpSocket raw;
        REQUIRE(raw.open(0));
        Guest guest;
        REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
        Address     at;
        const Bytes hello = receiveNext(raw, &at);
        REQUIRE(hello.size() >= 12u);
        std::vector<size_t> refused;
        for (const size_t size : {MAX_PAYLOAD + 1, MAX_PAYLOAD}) {
            Bytes reason(1 + size, 7);
            reason[0] = static_cast<uint8_t>(Refusal::Host);
            const Bytes refuse = datagram(REFUSE, tokenOf(hello), reason);
            REQUIRE(raw.send(at, refuse.data(), refuse.size()));
            for (const auto& e : eventsOf(guest)) {
                if (e.kind == Guest::Event::Kind::Refused) refused.push_back(e.bytes.size());
            }
        }
        CHECK(refused == std::vector<size_t>{MAX_PAYLOAD});
    }
}

TEST("an end that cannot open or connect answers false and stays closed") {
    UdpSocket holder;
    REQUIRE(holder.open(0));
    Host host;
    CHECK(!host.open(holder.localPort(), PROTOCOL));
    CHECK(!host.isOpen());
    CHECK(host.localPort() == 0u);
    Guest guest;
    CHECK(!guest.connect(Address{}, PROTOCOL, nullptr, 0));
    CHECK(!guest.isOpen());
#if defined(_WIN32)
    Vkm::Test::skip("a guest's socket is kept from opening by the descriptor limit, which Windows has not");
#else
    // At the lowest free descriptor, the guest's socket would exceed the limit.
    const int lowest = lowestFreeDescriptor();
    rlimit before{};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &before) == 0);
    rlimit none = before;
    none.rlim_cur = static_cast<rlim_t>(lowest);
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &none) == 0);
    const bool connected = guest.connect(loopback(holder.localPort()), PROTOCOL, nullptr, 0);
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &before) == 0);
    CHECK(!connected);
    CHECK(!guest.isOpen());
    CHECK(guest.localPort() == 0u);
#endif
}
