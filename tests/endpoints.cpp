// Host and Guest over the loopback.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
    #include "vkm_network/detail/winsock_api.h"

    #include <tlhelp32.h>
#else
    #include <netinet/in.h>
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
using Vkm::Network::GUEST_BACKLOG;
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

Bytes connectedBody(uint16_t sequence, const Bytes& payload = {}) {
    // It acknowledges nothing and carries no messages, so all but the sequence is 0.
    Bytes bytes(11, 0);
    writeLittleEndian(&bytes[0], sequence);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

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

Address connectChallenged(UdpSocket& raw, Guest& guest, uint64_t token) {
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    Address at;
    const Bytes hello = receiveNext(raw, &at);
    REQUIRE(hello.size() >= 12u);
    return answersChallenge(raw, guest, at, tokenOf(hello), token) ? at : Address{};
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

bool unusedAsNew(const Host::Event& e, bool handedOn) {
    using Kind = Host::Event::Kind;
    const Host::Event fresh;
    const auto uses = [&](std::initializer_list<Kind> kinds) {
        return handedOn && std::find(kinds.begin(), kinds.end(), e.kind) != kinds.end();
    };
    return (handedOn || e.kind == fresh.kind)
        && (uses({Kind::Payload, Kind::Message, Kind::Leave}) || e.peer == fresh.peer)
        && (uses({Kind::Join}) || e.from == fresh.from)
        && (uses({Kind::Join, Kind::Payload, Kind::Message}) || e.bytes == fresh.bytes)
        && (uses({Kind::Payload}) || e.acknowledged == fresh.acknowledged)
        && (uses({Kind::Leave}) || e.ending == fresh.ending);
}

bool unusedAsNew(const Guest::Event& e, bool handedOn) {
    using Kind = Guest::Event::Kind;
    const Guest::Event fresh;
    const auto uses = [&](std::initializer_list<Kind> kinds) {
        return handedOn && std::find(kinds.begin(), kinds.end(), e.kind) != kinds.end();
    };
    return (handedOn || e.kind == fresh.kind)
        && (uses({Kind::Refused}) || e.refusal == fresh.refusal)
        && (uses({Kind::Welcome, Kind::Refused, Kind::Payload, Kind::Message}) || e.bytes == fresh.bytes)
        && (uses({Kind::Payload}) || e.acknowledged == fresh.acknowledged)
        && (uses({Kind::Leave}) || e.ending == fresh.ending);
}

std::vector<uint64_t> threadIds() {
    std::vector<uint64_t> ids;
#if defined(_WIN32)
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return ids;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID == GetCurrentProcessId()) ids.push_back(entry.th32ThreadID);
    }
    CloseHandle(snapshot);
#else
    std::error_code error;
    std::filesystem::directory_iterator task("/proc/self/task", error);
    for (const std::filesystem::directory_iterator end; !error && task != end; task.increment(error)) {
        ids.push_back(std::stoull(task->path().filename().string()));
    }
    if (error) ids.clear();
#endif
    std::sort(ids.begin(), ids.end());
    return ids;
}

} // namespace

TEST("a guest joins a host, and each end gets what the other sends") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.welcomed());
    // The clocks do not move, so what the host hears is the guest's answer to its Welcome, and not a keep-alive.
    WAIT_FOR(ends.frame(0.0f) && ends.joined());

    REQUIRE(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.atHost.front().bytes == SAID_HELLO);
    CHECK(ends.atHost.front().from == loopback(ends.guest.localPort()));
    CHECK(ends.peer != NO_PEER);
    CHECK(ends.atGuest.front().kind == Guest::Event::Kind::Welcome);
    CHECK(ends.atGuest.front().bytes == SAID_WELCOME);

    const Bytes up   = {1, 2, 3};
    const Bytes down = {4, 5, 6, 7};
    REQUIRE(ends.guest.send(up.data(), up.size()));
    REQUIRE(ends.host.send(ends.peer, down.data(), down.size()));
    WAIT_FOR(ends.frame() && !ends.payloadsAtHost().empty() && !ends.payloadsAtGuest().empty());
    CHECK(ends.payloadsAtHost() == std::vector<Bytes>{up});
    CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{down});
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Payload) CHECK(e.peer == ends.peer);
    }
    CHECK(ends.guest.isOpen());
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
}

TEST("a host hands on no Join until the guest's token comes back from the guest's address") {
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
    const Bytes stolen = datagram(HELLO, tokenOf(challenge), helloBody(PROTOCOL));
    REQUIRE(other.send(host, stolen.data(), stolen.size()));
    CHECK(ends.answer(other).size() == 20u);
    CHECK(ends.atHost.empty());

    const Bytes proven = datagram(HELLO, tokenOf(challenge), helloBody(PROTOCOL));
    REQUIRE(raw.send(host, proven.data(), proven.size()));
    WAIT_FOR(ends.frame() && !ends.atHost.empty());
    CHECK(ends.atHost.front().kind == Host::Event::Kind::Join);
    CHECK(ends.atHost.front().bytes == SAID_HELLO);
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

TEST("a forged Challenge or Refuse without the guest's token does not stop its join") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());

    bool forged = false;
    const auto forge = [&] {
        relay.pump();
        if (forged || !relay.guest) return;
        forged = true;
        // This forger knows both addresses but never saw the Hello, so it guesses the token.
        Bytes echo(8, 0x55);
        const Bytes challenge = datagram(CHALLENGE, 0x77, echo);
        const Bytes refusal   = datagram(REFUSE, 0x77, {static_cast<uint8_t>(Refusal::Host)});
        relay.front.send(relay.guest, challenge.data(), challenge.size());
        relay.front.send(relay.guest, refusal.data(), refusal.size());
    };
    WAIT_FOR(ends.frame(FRAME, forge) && ends.welcomed());
    CHECK(forged);
    CHECK(ends.count(Guest::Event::Kind::Refused) == 0u);
    REQUIRE(ends.atGuest.size() == 1u);
    CHECK(ends.atGuest.front().bytes == SAID_WELCOME);
}

TEST("a forged datagram with another token changes nothing, even when it is numbered far ahead") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, [&] { relay.pump(); }) && ends.welcomed());

    // A connection that took this number would refuse every real datagram after it.
    Bytes header(10, 0);
    writeLittleEndian(&header[0], uint16_t{30000});
    header.push_back(0);
    const Bytes forged = datagram(DATA, 0x1111, header);
    relay.back.send(relay.host, forged.data(), forged.size());
    relay.front.send(relay.guest, forged.data(), forged.size());

    const Bytes up   = {1};
    const Bytes down = {2};
    const auto sendEach = [&] {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        relay.pump();
    };
    WAIT_FOR(ends.frame(FRAME, sendEach) && ends.payloadsAtHost().size() >= 3 && ends.payloadsAtGuest().size() >= 3);
    CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
    CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);
    for (const Bytes& payload : ends.payloadsAtHost()) {
        if (!payload.empty()) CHECK(payload == up);
    }
    for (const Bytes& payload : ends.payloadsAtGuest()) CHECK(payload == down);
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

TEST("an unanswered Hello is repeated every HELLO_SECONDS") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    Address from;
    REQUIRE(!receiveNext(raw, &from).empty());

    // Every four of these frames add up to HELLO_SECONDS exactly, so ten more Hellos go out.
    size_t hellos = 0;
    Guest::Event event;
    for (int frame = 0; frame < 40; ++frame) {
        guest.update(Guest::HELLO_SECONDS / 4);
        while (guest.poll(event)) {}
        hellos += receiveAll(raw);
    }
    CHECK(hellos == 10u);
}

TEST("leaving, dropping a peer or closing the host ends the connection at the other end at once") {
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.welcomed());
        ends.guest.leave();
        CHECK(ends.guest.localPort() == 0u);
        WAIT_FOR(ends.frame() && ends.count(Host::Event::Kind::Leave) > 0);
        CHECK(ends.atHost.back().peer == ends.peer);
        CHECK(ends.atHost.back().ending == Ending::Goodbye);
        // No second Leave follows once the silence passes the time-out.
        for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        CHECK(ends.count(Host::Event::Kind::Leave) == 1u);
    }
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.welcomed());
        ends.host.drop(ends.peer);
        WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Leave) > 0);
        CHECK(ends.atGuest.back().ending == Ending::Goodbye);
        CHECK(!ends.guest.isOpen());
        CHECK(ends.guest.localPort() == 0u);
        for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
    }
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.welcomed());
        CHECK(ends.host.isOpen());
        ends.host.close();
        CHECK(!ends.host.isOpen());
        CHECK(ends.host.localPort() == 0u);
        WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Leave) > 0);
        CHECK(ends.atGuest.back().ending == Ending::Goodbye);
    }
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
        CHECK(leaveAt([&] { ends.pollHost(step); }, [&] { return ends.count(Host::Event::Kind::Leave) > 0; }, timeout) == timeout);
    }
    {
        // The host sends nothing after the Welcome, so the guest's count starts at the update that took it.
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.welcomed());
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
        // Only keep-alives are sent. The last one may still be on its way.
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.welcomed());
        const int frames = updatesPast(4 * TIMEOUT_SECONDS, step);
        for (int i = 0; i < frames; ++i) ends.frame(step);
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
        CHECK(ends.count(Guest::Event::Kind::Payload) + 1 >= static_cast<size_t>(frames / updatesPast(KEEPALIVE_SECONDS, step)));
        CHECK(ends.payloadsAtGuest().empty());
    }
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

TEST("a guest that is challenged but never welcomed gives up after TIMEOUT_SECONDS") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest         guest;
    const Address at = connectChallenged(raw, guest, 0x1111);
    REQUIRE(at);

    // A frame is longer than HELLO_SECONDS, so the guest answers each Challenge at once.
    const float step = 0.2f;
    Guest::Event event;
    int leftAt = 0;
    for (int i = 1; i <= updatesPast(TIMEOUT_SECONDS, step) + 1 && leftAt == 0; ++i) {
        sendChallenge(raw, at, 0x1111, 0x1111);
        land();
        guest.update(step);
        while (guest.poll(event)) {
            if (event.kind == Guest::Event::Kind::Leave && event.ending == Ending::Silence) leftAt = i;
        }
    }
    CHECK(leftAt == updatesPast(TIMEOUT_SECONDS, step));
}

TEST("an update lets a host read as many datagrams as its backlog, and the next one the rest") {
    Ends ends(BACKLOG);
    UdpSocket raw;
    REQUIRE(raw.open(0));
    ends.admitting = false;
    const Bytes proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));

    const size_t sent = BACKLOG + 50;
    for (size_t i = 0; i < sent; ++i) {
        REQUIRE(raw.send(loopback(ends.host.localPort()), proven.data(), proven.size()));
    }
    size_t joins = 0;
    Host::Event event;
    const auto read = [&] {
        while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
    };
    land();
    ends.host.update(FRAME);
    read();
    read();
    CHECK(joins == BACKLOG);

    ends.host.update(FRAME);
    read();
    CHECK(joins == sent);
}

TEST("a payload that the guest refuses is not acknowledged to its host") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());

    // Polls the guest until it hands on a payload. False when it hands on none.
    const auto takePayload = [&] {
        land();
        ends.guest.update(0.0f);
        Guest::Event event;
        while (ends.guest.poll(event)) {
            if (event.kind == Guest::Event::Kind::Payload) return true;
        }
        return false;
    };
    const Bytes payload    = {1};
    const uint16_t refused = ends.host.nextSequence(ends.peer);
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(takePayload());
    ends.guest.refusePayload();
    const uint16_t taken = ends.host.nextSequence(ends.peer);
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(takePayload());

    const Bytes up = {2};
    const uint16_t upSequence = ends.guest.nextSequence();
    REQUIRE(ends.guest.send(up.data(), up.size()));
    WAIT_FOR(ends.frame() && !ends.payloadsAtHost().empty());
    const std::vector<uint16_t> acknowledged = acknowledgedIn(ends.atHost);
    CHECK(std::find(acknowledged.begin(), acknowledged.end(), taken) != acknowledged.end());
    CHECK(std::find(acknowledged.begin(), acknowledged.end(), refused) == acknowledged.end());

    // The host's acknowledgement names the number that the guest's send was given.
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    WAIT_FOR(ends.frame() && !ends.payloadsAtGuest().empty());
    const std::vector<uint16_t> atGuest = acknowledgedIn(ends.atGuest);
    CHECK(std::find(atGuest.begin(), atGuest.end(), upSequence) != atGuest.end());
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
    CHECK(ends.messagesAtHost() == up);
    CHECK(ends.messagesAtGuest() == down);
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Message) CHECK(e.peer == ends.peer);
    }
}

TEST("a thousand messages said in one frame arrive once and in order") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    std::vector<Bytes> said;
    for (uint32_t i = 0; i < 1000; ++i) {
        Bytes message(4);
        writeLittleEndian(message.data(), i);
        said.push_back(message);
        REQUIRE(ends.guest.say(message.data(), message.size()));
        REQUIRE(ends.host.say(ends.peer, message.data(), message.size()));
    }
    const auto send = [&] {
        ends.guest.send(nullptr, 0);
        ends.host.send(ends.peer, nullptr, 0);
    };
    WAIT_FOR(
        ends.frame(FRAME, send) && ends.messagesAtHost().size() >= said.size() && ends.messagesAtGuest().size() >= said.size()
    );
    CHECK(ends.messagesAtHost() == said);
    CHECK(ends.messagesAtGuest() == said);
}

TEST("a payload of MAX_PAYLOAD fills a datagram, and a message waits for one with room") {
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

    const Bytes most(MAX_PAYLOAD, 0x33);
    const Bytes message = {42};
    REQUIRE(ends.host.say(ends.peer, message.data(), message.size()));
    REQUIRE(ends.host.send(ends.peer, most.data(), most.size()));
    WAIT_FOR(ends.frame(FRAME, pump) && !ends.payloadsAtGuest().empty());
    CHECK(largest == UdpSocket::MAX_DATAGRAM);
    CHECK(ends.payloadsAtGuest().front() == most);
    CHECK(ends.messagesAtGuest().empty());

    const Bytes small = {1};
    REQUIRE(ends.host.send(ends.peer, small.data(), small.size()));
    WAIT_FOR(ends.frame(FRAME, pump) && !ends.messagesAtGuest().empty());
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{message});
}

TEST("messages fill the room that a datagram's payload leaves, and the rest wait for the next") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());

    // Room for the messages' three bytes of header and for two of the longest, each with a byte for its length.
    const size_t longest = Vkm::Network::MAX_MESSAGE_BYTES;
    const Bytes  first(longest, 1);
    const Bytes  second(longest, 2);
    const Bytes  third(50, 3);
    const Bytes  payload(MAX_PAYLOAD + 1 - 3 - 2 * (1 + longest), 0x33);
    for (const Bytes& message : {first, second, third}) {
        REQUIRE(ends.host.say(ends.peer, message.data(), message.size()));
    }
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    WAIT_FOR(ends.frame() && !ends.payloadsAtGuest().empty());
    CHECK(ends.payloadsAtGuest().front() == payload);
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{first, second});

    REQUIRE(ends.host.send(ends.peer, nullptr, 0));
    WAIT_FOR(ends.frame() && ends.messagesAtGuest().size() == 3u);
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{first, second, third});
}

TEST("a datagram that is cut short or whose messages do not decode is dropped") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, [&] { relay.pump(); }) && ends.welcomed());

    // First cut to the header alone. Then, twice, a flag says that messages follow when none do.
    const Bytes payload = {5, 5, 5};
    for (int mangle = 0; mangle < 3; ++mangle) {
        relay.carry = [&](bool up, Bytes& bytes) {
            if (!up || bytes[3] != DATA) return true;
            if (mangle == 0) {
                bytes.resize(22);
            } else {
                bytes.resize(23);
                bytes[22] = 0x01;
            }
            return true;
        };
        ends.guest.send(payload.data(), payload.size());
        // Cut to its header, a datagram is dropped before its messages are read. Only the first one that does not decode is logged.
        const auto pump = [&] { relay.pump(); };
        if (mangle == 1) WAIT_FOR(ends.frame(0.0f, pump) && Vkm::Test::countInLog("did not decode") == 1);
        ends.listen(pump);
        CHECK(Vkm::Test::countInLog("did not decode") == (mangle == 0 ? 0 : 1));
    }
    CHECK(ends.payloadsAtHost().empty());
    CHECK(ends.messagesAtHost().empty());

    relay.carry = [](bool, Bytes&) { return true; };
    const auto send = [&] {
        ends.guest.send(payload.data(), payload.size());
        relay.pump();
    };
    WAIT_FOR(ends.frame(FRAME, send) && !ends.payloadsAtHost().empty());
    CHECK(ends.payloadsAtHost().front() == payload);

    // The next conversation logs it again.
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, [&] { relay.pump(); }) && ends.count(Guest::Event::Kind::Welcome) == 2u);
    relay.carry = [&](bool up, Bytes& bytes) {
        if (!up || bytes[3] != DATA) return true;
        bytes.resize(23);
        bytes[22] = 0x01;
        return true;
    };
    ends.guest.send(payload.data(), payload.size());
    WAIT_FOR(ends.frame(FRAME, [&] { relay.pump(); }) && Vkm::Test::countInLog("did not decode") == 2);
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

TEST("with asserts on, a call that breaks the rules of a host or a guest stops the program") {
    if (!Vkm::Log::ASSERTS) Vkm::Test::skip("the library's asserts are off in this build");
    using Vkm::Test::Ended;
    using Vkm::Test::inChild;

    const float nan      = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const float most     = std::numeric_limits<float>::max();
    for (const float time : {-1.0f, -infinity, infinity, nan}) {
        CHECK(inChild([time] { Host().update(time); }) == Ended::Stopped);
        CHECK(inChild([time] { Guest().update(time); }) == Ended::Stopped);
    }
    CHECK(inChild([most] { Host().update(most); }) == Ended::Returned);
    CHECK(inChild([most] { Guest().update(most); }) == Ended::Returned);
    CHECK(inChild([] { Host().send(42, nullptr, 0); }) == Ended::Stopped);
    CHECK(inChild([] { static_cast<void>(Host().admit(Host::Event{}, nullptr, 0)); }) == Ended::Stopped);
    const auto helloAtNull = [] { static_cast<void>(Guest().connect(loopback(1), PROTOCOL, nullptr, 2)); };
    CHECK(inChild(helloAtNull) == Ended::Stopped);
    const auto openWithoutRoom    = [] { static_cast<void>(Host().open(0, PROTOCOL, 0)); };
    const auto connectWithoutRoom = [] { static_cast<void>(Guest().connect(loopback(1), PROTOCOL, nullptr, 0, 0)); };
    CHECK(inChild(openWithoutRoom) == Ended::Stopped);
    CHECK(inChild(connectWithoutRoom) == Ended::Stopped);
    const auto sentAtNull = [](void (*send)(Ends&)) {
        return inChild([send] {
            Ends ends;
            ends.connect();
            WAIT_FOR(ends.frame() && ends.joined());
            send(ends);
        });
    };
    CHECK(sentAtNull([](Ends& ends) { ends.host.send(ends.peer, nullptr, 2); }) == Ended::Stopped);
    CHECK(sentAtNull([](Ends& ends) { ends.guest.send(nullptr, 2); }) == Ended::Stopped);
    CHECK(inChild([] { Guest().refusePayload(); }) == Ended::Stopped);
    CHECK(inChild([] { Host().update(0.0f); }) == Ended::Returned);

    // Takes a Join, runs a step, and then answers the Join.
    using Step = void (*)(Ends&, const Host::Event&);
    const auto answeredAfter = [](Step step, Step answer) {
        return inChild([step, answer] {
            Ends      ends;
            UdpSocket raw;
            REQUIRE(raw.open(0));
            const Host::Event join = ends.joinOf(raw);
            step(ends, join);
            answer(ends, join);
        });
    };
    const Step update       = [](Ends& ends, const Host::Event&) { ends.host.update(0.0f); };
    const Step close        = [](Ends& ends, const Host::Event&) { ends.host.close(); };
    const Step refuse       = [](Ends& ends, const Host::Event& join) { ends.host.refuse(join, nullptr, 0); };
    const Step refuseAtNull = [](Ends& ends, const Host::Event& join) { ends.host.refuse(join, nullptr, 2); };
    const Step none = [](Ends&, const Host::Event&) {};
    const Step poll = [](Ends& ends, const Host::Event&) {
        Host::Event event;
        static_cast<void>(ends.host.poll(event));
    };
    const Step admit = [](Ends& ends, const Host::Event& join) {
        static_cast<void>(ends.host.admit(join, nullptr, 0));
    };
    const Step admitAtNull = [](Ends& ends, const Host::Event& join) {
        static_cast<void>(ends.host.admit(join, nullptr, 2));
    };
    CHECK(answeredAfter(update, admit) == Ended::Stopped);
    CHECK(answeredAfter(poll, admit) == Ended::Stopped);
    CHECK(answeredAfter(close, admit) == Ended::Stopped);
    CHECK(answeredAfter(admit, admit) == Ended::Stopped);
    CHECK(answeredAfter(refuse, admit) == Ended::Stopped);
    CHECK(answeredAfter(update, refuse) == Ended::Stopped);
    CHECK(answeredAfter(admit, refuse) == Ended::Stopped);
    CHECK(answeredAfter(none, admit) == Ended::Returned);
    CHECK(answeredAfter(none, refuse) == Ended::Returned);
    CHECK(answeredAfter(none, admitAtNull) == Ended::Stopped);
    CHECK(answeredAfter(none, refuseAtNull) == Ended::Stopped);

    // The application made this event itself.
    CHECK(answeredAfter(none, [](Ends& ends, const Host::Event& join) {
        Host::Event made = join;
        made.from = loopback(1);
        ends.host.refuse(made, nullptr, 0);
    }) == Ended::Stopped);

    // Too late: the step sent the acknowledgement, closed the connection, or polled without a payload.
    const auto refusedAfter = [](void (*step)(Ends&)) {
        return inChild([step] {
            Ends ends;
            ends.connect();
            WAIT_FOR(ends.frame() && ends.joined());
            const Bytes one = {1};
            REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
            land();
            ends.guest.update(0.0f);
            Guest::Event event;
            while (ends.guest.poll(event)) {
                if (event.kind != Guest::Event::Kind::Payload || event.bytes != one) continue;
                step(ends);
                ends.guest.refusePayload();
                return;
            }
        });
    };
    CHECK(refusedAfter([](Ends& ends) { REQUIRE(ends.guest.send(nullptr, 0)); }) == Ended::Stopped);
    CHECK(refusedAfter([](Ends& ends) { ends.guest.leave(); }) == Ended::Stopped);
    CHECK(refusedAfter([](Ends& ends) {
        Guest::Event next;
        while (ends.guest.poll(next)) {}
    }) == Ended::Stopped);

    const auto allowed = [](float seconds) {
        return inChild([seconds] {
            Ends ends;
            ends.connect();
            WAIT_FOR(ends.frame() && ends.joined());
            ends.host.setTimeout(ends.peer, seconds);
        });
    };
    const float under = std::nextafter(Vkm::Network::TIMEOUT_SECONDS, 0.0f);
    for (const float seconds : {0.0f, -1.0f, under, infinity, nan}) CHECK(allowed(seconds) == Ended::Stopped);
    CHECK(allowed(Vkm::Network::TIMEOUT_SECONDS) == Ended::Returned);
    CHECK(allowed(most) == Ended::Returned);
}

TEST("bytes past MAX_PAYLOAD are refused and logged once, and nothing is sent") {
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
}

TEST("a forged datagram with another token hands on none of its messages") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());
    WAIT_FOR(ends.frame(FRAME, [&] { relay.pump(); }) && ends.welcomed());

    // An inbox that took this message would skip the guest's real first one as a copy.
    Vkm::Network::Outbox forger;
    const Bytes lie = {6, 6, 6};
    REQUIRE(forger.push(lie.data(), lie.size()));
    Bytes bits;
    Vkm::Network::BitWriter writer(bits, 64);
    forger.write(writer, 8 * 64);
    Bytes body(10, 0);
    writeLittleEndian(&body[0], uint16_t{1});
    body.insert(body.end(), bits.begin(), bits.end());
    const Bytes forged = datagram(DATA, 0x2222, body);
    relay.back.send(relay.host, forged.data(), forged.size());

    const std::vector<Bytes> said = {{1}, {2}};
    for (const Bytes& message : said) REQUIRE(ends.guest.say(message.data(), message.size()));
    const Bytes tick = {0};
    const auto send = [&] {
        ends.guest.send(tick.data(), tick.size());
        relay.pump();
    };
    WAIT_FOR(ends.frame(FRAME, send) && ends.messagesAtHost().size() >= said.size());
    CHECK(ends.messagesAtHost() == said);
}

TEST("a datagram that is dropped counts as a read, and opening again does not renew the limit") {
    Ends ends(BACKLOG);
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host = loopback(ends.host.localPort());
    ends.admitting = false;
    const Bytes hello  = datagram(HELLO, 1, helloBody(PROTOCOL));
    const Bytes proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));
    const Bytes junk   = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};

    // Three quarters of the reads go to datagrams that the host drops. Only as many Hellos are then taken as they left room for.
    const size_t junked = BACKLOG * 3 / 4;
    const size_t room   = BACKLOG - junked;
    for (size_t i = 0; i < junked; ++i) REQUIRE(raw.send(host, junk.data(), junk.size()));
    for (size_t i = 0; i < room + 10; ++i) REQUIRE(raw.send(host, proven.data(), proven.size()));
    land();
    ends.host.update(FRAME);
    size_t joins = 0;
    Host::Event event;
    const auto read = [&] {
        while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
    };
    read();
    read();
    CHECK(joins == room);

    REQUIRE(ends.host.open(0, PROTOCOL, BACKLOG));
    REQUIRE(raw.send(loopback(ends.host.localPort()), hello.data(), hello.size()));
    land();
    while (ends.host.poll(event)) {}
    CHECK(receiveAll(raw) == 0u);
    ends.host.update(FRAME);
    while (ends.host.poll(event)) {}
    CHECK(receiveNext(raw).size() == 20u);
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

TEST("a host repeats a Welcome only for its guest's token and only until the guest answers") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    // Every Welcome is kept from the guest, so the test can speak in its name.
    bool holdHellos = false;
    size_t dataDown = 0;
    size_t hellosUp = 0;
    uint64_t token  = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up && bytes[3] == HELLO) {
            token = tokenOf(bytes);
            ++hellosUp;
            if (holdHellos) return false;
        }
        if (!up && bytes[3] == DATA) ++dataDown;
        return up || bytes[3] != WELCOME;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.peer != NO_PEER);

    // Each Hello would draw a new Welcome, and then no keep-alive would fall due, so the Hellos are held back. Neither a send nor a keep-alive goes out before the Welcome has arrived.
    holdHellos = true;
    const Bytes payload = {1};
    bool sent = false;
    for (int i = 0; i < updatesPast(KEEPALIVE_SECONDS, FRAME); ++i) {
        sent = ends.host.send(ends.peer, payload.data(), payload.size()) || sent;
        ends.frame(FRAME, pump);
    }
    CHECK(!sent);
    CHECK(dataDown == 0u);

    // The test itself now reads what the host sends to the guest's address.
    const auto flush = [&] {
        land();
        ends.pollHost(0.0f);
        receiveAll(relay.back);
    };
    // The Welcome that answers a Hello with the token @p carried, or nothing.
    const auto welcomeFor = [&](uint64_t carried) {
        const Bytes hello = datagram(HELLO, carried, helloBody(PROTOCOL));
        relay.back.send(relay.host, hello.data(), hello.size());
        land();
        ends.pollHost(0.0f);
        Bytes bytes;
        do bytes = receiveNext(relay.back); while (!bytes.empty() && bytes[3] != WELCOME);
        return bytes;
    };
    flush();
    CHECK(welcomeFor(token ^ 1u).empty());
    const Bytes again = welcomeFor(token);
    REQUIRE(!again.empty());

    // The first Welcome the guest gets. One sent after it is not taken as a second.
    REQUIRE(relay.front.send(relay.guest, again.data(), again.size()));
    WAIT_FOR(ends.frame() && ends.welcomed());
    flush();
    const Bytes later = welcomeFor(token);
    REQUIRE(!later.empty());
    REQUIRE(relay.front.send(relay.guest, later.data(), later.size()));
    land();
    ends.pollGuest(0.0f);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);

    // Once the host has the guest's first packet, its sends go out and a Hello draws no new Welcome.
    receiveAll(relay.front);
    hellosUp = 0;
    const auto send = [&] {
        ends.guest.send(payload.data(), payload.size());
        relay.pump();
    };
    WAIT_FOR(ends.frame(FRAME, send) && !ends.payloadsAtHost().empty());
    // Long enough for a Hello that the guest wrongly still sends.
    for (int i = 0; i < updatesPast(Guest::HELLO_SECONDS, FRAME); ++i) ends.frame(FRAME, pump);
    CHECK(ends.host.send(ends.peer, payload.data(), payload.size()));
    flush();
    CHECK(welcomeFor(token).empty());
    CHECK(hellosUp == 0u);
}

TEST("a Welcome or a Data of another version is dropped") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    uint8_t version = 2;
    relay.carry = [&](bool, Bytes& bytes) {
        if (bytes[3] == WELCOME || bytes[3] == DATA) bytes[2] = version;
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.peer != NO_PEER);
    ends.listen(pump);
    CHECK(!ends.welcomed());

    version = 1;
    const Bytes up   = {1};
    const Bytes down = {2};
    const auto send = [&] {
        ends.guest.send(up.data(), up.size());
        relay.pump();
    };
    WAIT_FOR(ends.frame(FRAME, send) && !ends.payloadsAtHost().empty());
    ends.listen(pump);
    ends.atHost.clear();
    ends.atGuest.clear();

    version = 2;
    for (int i = 0; i < 50; ++i) {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        ends.frame(FRAME, pump);
    }
    ends.listen(pump);
    CHECK(ends.payloadsAtHost().empty());
    CHECK(ends.payloadsAtGuest().empty());
}

TEST("a Goodbye of another version is dropped at either end") {
    for (const bool guestLeaves : {true, false}) {
        Ends ends;
        Relay relay(ends.host.localPort());
        size_t goodbyes = 0;
        relay.carry = [&](bool, Bytes& bytes) {
            if (bytes[3] != GOODBYE) return true;
            ++goodbyes;
            bytes[2] = 2;
            return true;
        };
        ends.connect(relay.address());
        const auto pump = [&] { relay.pump(); };
        WAIT_FOR(ends.frame(FRAME, pump) && ends.joined());

        if (guestLeaves) ends.guest.leave();
        else             ends.host.drop(ends.peer);
        WAIT_FOR(ends.frame(0.0f, pump) && goodbyes > 0);
        ends.listen(pump);
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
    }
}

TEST("a host that is opened again takes no earlier token, and logs again what it logs once") {
    Host host;
    REQUIRE(host.open(0, PROTOCOL));
    UdpSocket raw;
    REQUIRE(raw.open(0));
    size_t joins = 0;
    const Bytes onePast(MAX_PAYLOAD + 1, 7);
    const auto exchange = [&](const Bytes& sent) {
        raw.send(loopback(host.localPort()), sent.data(), sent.size());
        land();
        host.update(0.0f);
        Host::Event event;
        while (host.poll(event)) {
            if (event.kind != Host::Event::Kind::Join) continue;
            ++joins;
            host.refuse(event, onePast.data(), onePast.size());
        }
        return receiveNext(raw);
    };

    const uint64_t first = tokenOf(exchange(datagram(HELLO, 1, helloBody(PROTOCOL))));
    exchange(datagram(HELLO, first, helloBody(PROTOCOL + 1)));
    exchange(datagram(HELLO, first, helloBody(PROTOCOL)));
    REQUIRE(joins == 1u);

    REQUIRE(host.open(0, PROTOCOL));
    const Bytes challenge = exchange(datagram(HELLO, first, helloBody(PROTOCOL)));
    CHECK(joins == 1u);
    REQUIRE(challenge.size() == 20u);
    const uint64_t second = tokenOf(challenge);
    exchange(datagram(HELLO, second, helloBody(PROTOCOL + 1)));
    exchange(datagram(HELLO, second, helloBody(PROTOCOL)));
    REQUIRE(joins == 2u);

    CHECK(Vkm::Test::countInLog("it speaks protocol") == 2);
    CHECK(Vkm::Test::countInLog("Refusing 1178 bytes to send") == 2);
}

TEST("a guest refuses to connect to the null address") {
    Guest guest;
    CHECK(!guest.connect(Address{}, PROTOCOL, nullptr, 0));
    CHECK(!guest.isOpen());
}

TEST("a guest sends no payload before its Welcome") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    const Bytes one = {1};
    CHECK(!guest.send(one.data(), one.size()));
    CHECK(receiveAll(raw) == 1u);
}

TEST("a closed guest keeps no message") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    const Bytes one = {1};
    CHECK(!guest.say(one.data(), one.size()));
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    guest.leave();
    CHECK(!guest.say(one.data(), one.size()));
}

TEST("an update lets a guest read as many datagrams as its backlog, even when it connects again") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest        guest;
    Guest::Event event;
    Address      at;
    // Returns the token of the guest's Hello. The goodbye from its earlier port may come first, and is skipped.
    const auto connect = [&] {
        REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0, BACKLOG));
        Bytes hello;
        do {
            hello = receiveNext(raw, &at);
            REQUIRE(hello.size() >= 12u);
        } while (hello[3] != HELLO);
        return tokenOf(hello);
    };
    const auto spend = [&] { spendReads(raw, at, [&] { while (guest.poll(event)) {} }); };
    // Whether the guest answers a Challenge before the next update.
    const auto answersAtOnce = [&](uint64_t hello, uint64_t token) {
        sendChallenge(raw, at, hello, token);
        land();
        while (guest.poll(event)) {}
        const Bytes answer = receiveNext(raw);
        return !answer.empty() && tokenOf(answer) == token;
    };

    // Each update passes no time, so only a Challenge draws a Hello.
    connect();
    guest.update(0.0f);
    spend();
    CHECK(!answersAtOnce(connect(), 0x5555));
    guest.update(0.0f);
    while (guest.poll(event)) {}
    const Bytes answer = receiveNext(raw);
    REQUIRE(!answer.empty());
    CHECK(tokenOf(answer) == 0x5555u);

    // An update of a closed guest renews the limit too.
    spend();
    guest.leave();
    guest.update(0.0f);
    CHECK(answersAtOnce(connect(), 0x6666));
}

TEST("a guest that is given no backlog reads in an update as many datagrams as one host sends") {
    const Bytes junk = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};
    UdpSocket   raw;
    REQUIRE(raw.open(0));
    // Whether the guest takes a Refuse behind @p junked datagrams in one update.
    const auto refusedBehind = [&](size_t junked) {
        Guest guest;
        REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
        Address at;
        Bytes   hello;
        // The goodbye of the guest before may come first, and is skipped.
        do {
            hello = receiveNext(raw, &at);
            REQUIRE(hello.size() >= 12u);
        } while (hello[3] != HELLO);
        for (size_t i = 0; i < junked; ++i) REQUIRE(raw.send(at, junk.data(), junk.size()));
        const Bytes refusal = datagram(REFUSE, tokenOf(hello), {static_cast<uint8_t>(Refusal::Host)});
        REQUIRE(raw.send(at, refusal.data(), refusal.size()));
        land();
        guest.update(0.0f);
        Guest::Event event;
        while (guest.poll(event)) {
            if (event.kind == Guest::Event::Kind::Refused) return true;
        }
        return false;
    };
    CHECK(refusedBehind(GUEST_BACKLOG - 1));
    CHECK(!refusedBehind(GUEST_BACKLOG));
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

TEST("a Goodbye carries no messages") {
    Ends   ends;
    Relay  relay(ends.host.localPort());
    size_t goodbyeBytes = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up && bytes[3] == GOODBYE) goodbyeBytes = bytes.size();
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.welcomed());
    const Bytes said = {3};
    REQUIRE(ends.guest.say(said.data(), said.size()));
    ends.guest.leave();
    WAIT_FOR(ends.frame(FRAME, pump) && ends.count(Host::Event::Kind::Leave) > 0);
    CHECK(goodbyeBytes == 23u);
    CHECK(ends.messagesAtHost().empty());
}

TEST("an end that is closed, or drops the peer, as it hands on a payload hands on no message after it") {
    const Bytes said    = {3};
    const Bytes payload = {4};
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.welcomed());
        REQUIRE(ends.guest.say(said.data(), said.size()));
        REQUIRE(ends.guest.send(payload.data(), payload.size()));
        Host::Event event;
        bool closed = false;
        land();
        ends.host.update(0.0f);
        while (!closed && ends.host.poll(event)) {
            if (event.kind != Host::Event::Kind::Payload || event.bytes != payload) continue;
            ends.host.close();
            closed = true;
        }
        REQUIRE(closed);
        CHECK(!ends.host.poll(event));
    }
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.welcomed());
        REQUIRE(ends.guest.say(said.data(), said.size()));
        REQUIRE(ends.guest.say(said.data(), said.size()));
        REQUIRE(ends.guest.send(payload.data(), payload.size()));
        Host::Event event;
        bool dropped = false;
        land();
        ends.host.update(0.0f);
        while (!dropped && ends.host.poll(event)) {
            if (event.kind != Host::Event::Kind::Payload || event.bytes != payload) continue;
            ends.host.drop(ends.peer);
            dropped = true;
        }
        REQUIRE(dropped);
        size_t after = 0;
        while (ends.host.poll(event)) ++after;
        CHECK(after == 0u);
    }
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        REQUIRE(ends.host.say(ends.peer, said.data(), said.size()));
        REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
        Guest::Event event;
        bool left = false;
        land();
        ends.guest.update(0.0f);
        while (!left && ends.guest.poll(event)) {
            if (event.kind != Guest::Event::Kind::Payload || event.bytes != payload) continue;
            ends.guest.leave();
            left = true;
        }
        REQUIRE(left);
        CHECK(!ends.guest.poll(event));
    }
}

TEST("an end that sends every frame sends no keep-alive") {
    Ends ends;
    ends.connect();
    const Bytes up   = {1};
    const Bytes down = {2};
    WAIT_FOR(ends.frame(FRAME, [&] { ends.guest.send(up.data(), up.size()); }) && !ends.payloadsAtHost().empty());
    ends.atHost.clear();
    ends.atGuest.clear();
    for (int i = 0; i < updatesPast(KEEPALIVE_SECONDS, FRAME); ++i) {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        ends.frame();
    }
    size_t keepAlives = 0;
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Payload && e.bytes.empty()) ++keepAlives;
    }
    for (const auto& e : ends.atGuest) {
        if (e.kind == Guest::Event::Kind::Payload && e.bytes.empty()) ++keepAlives;
    }
    CHECK(keepAlives == 0u);
    CHECK(!ends.payloadsAtGuest().empty());
}

TEST("an end counts only the time that its updates pass, not the time on the clock") {
    Ends silentGuest;
    silentGuest.connect();
    WAIT_FOR(silentGuest.frame() && silentGuest.joined());
    Ends silentHost;
    silentHost.connect();
    WAIT_FOR(silentHost.frame() && silentHost.joined());
    // This guest takes a payload with its clock still, so its silence starts there.
    const Bytes tick = {1};
    REQUIRE(silentHost.host.send(silentHost.peer, tick.data(), tick.size()));
    land();
    silentHost.pollGuest(0.0f);
    REQUIRE(!silentHost.payloadsAtGuest().empty());
    Ends quiet;
    quiet.connect();
    WAIT_FOR(quiet.frame() && quiet.joined());
    REQUIRE(quiet.guest.send(tick.data(), tick.size()));
    REQUIRE(quiet.host.send(quiet.peer, tick.data(), tick.size()));
    const uint16_t guestNext = quiet.guest.nextSequence();
    const uint16_t hostNext  = quiet.host.nextSequence(quiet.peer);
    UdpSocket nobody;
    REQUIRE(nobody.open(0));
    Guest unanswered;
    REQUIRE(unanswered.connect(loopback(nobody.localPort()), PROTOCOL, nullptr, 0));
    REQUIRE(!receiveNext(nobody).empty());

    // Each case comes to its limit. The silence is exactly TIMEOUT_SECONDS, and the keep-alives and the Hello are one float step short.
    const float silence        = KEEPALIVE_SECONDS;
    const int   silentUpdates  = static_cast<int>(Vkm::Network::TIMEOUT_SECONDS / silence);
    const float keepAliveShort = std::nextafter(KEEPALIVE_SECONDS, 0.0f);
    const float helloShort     = std::nextafter(Guest::HELLO_SECONDS, 0.0f);

    Guest::Event event;
    for (int i = 0; i < silentUpdates; ++i) {
        silentGuest.pollHost(silence);
        silentHost.pollGuest(silence);
    }
    quiet.frame(keepAliveShort);
    unanswered.update(helloShort);
    while (unanswered.poll(event)) {}

    // More wall time passes than the longest of these limits, and the updates pass no time.
    std::this_thread::sleep_for(std::chrono::duration<float>(Vkm::Network::TIMEOUT_SECONDS + 0.5f));
    silentGuest.pollHost(0.0f);
    silentHost.pollGuest(0.0f);
    quiet.frame(0.0f);
    unanswered.update(0.0f);
    while (unanswered.poll(event)) {}
    CHECK(silentGuest.count(Host::Event::Kind::Leave) == 0u);
    CHECK(silentHost.count(Guest::Event::Kind::Leave) == 0u);
    CHECK(quiet.guest.nextSequence() == guestNext);
    CHECK(quiet.host.nextSequence(quiet.peer) == hostNext);
    CHECK(receiveAll(nobody) == 0u);

    // Just enough in each case. A float minus its neighbor is exact.
    const float past = std::numeric_limits<float>::epsilon();
    silentGuest.pollHost(past);
    CHECK(silentGuest.count(Host::Event::Kind::Leave) == 1u);
    silentHost.pollGuest(past);
    CHECK(silentHost.count(Guest::Event::Kind::Leave) == 1u);
    quiet.frame(KEEPALIVE_SECONDS - keepAliveShort);
    CHECK(quiet.guest.nextSequence() == static_cast<uint16_t>(guestNext + 1));
    CHECK(quiet.host.nextSequence(quiet.peer) == static_cast<uint16_t>(hostNext + 1));
    unanswered.update(Guest::HELLO_SECONDS - helloShort);
    while (unanswered.poll(event)) {}
    CHECK(!receiveNext(nobody).empty());
}

TEST("a host and a guest leave no thread running after any of their calls") {
#if defined(_WIN32)
    // Winsock and the system's random source may start threads of the system's when they load. Load them before the count.
    WSADATA winsock;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
    closesocket(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    static_cast<void>(std::random_device{}());
#endif
    // The log writes on a thread of its own, which the suite's hooks started before the test.
    const std::vector<uint64_t> before = threadIds();
    if (before.empty()) {
        Vkm::Test::skip("no /proc/self/task or Toolhelp snapshot lists the process's threads here");
    }
    size_t leftRunning = 0;  // how many calls left a thread running
    const auto counted = [&] {
        const std::vector<uint64_t> now = threadIds();
        if (!std::includes(before.begin(), before.end(), now.begin(), now.end())) ++leftRunning;
    };
    {
        Host host;
        counted();
        Guest guest;
        counted();
        REQUIRE(host.open(0, PROTOCOL));
        counted();
        const Address at = loopback(host.localPort());
        counted();
        REQUIRE(guest.connect(at, PROTOCOL, SAID_HELLO.data(), SAID_HELLO.size()));
        counted();
        CHECK(guest.localPort() != 0u);
        counted();

        // One frame of both ends, with a count after each call. The host refuses the first Join and admits the next. The guest refuses the first payload that carries bytes.
        PeerId peer = NO_PEER;
        bool   refused        = false;
        bool   welcomed       = false;
        bool   answered       = false;
        bool   refusedPayload = false;
        size_t messagesAtHost  = 0;
        size_t messagesAtGuest = 0;
        const auto frame = [&](float seconds) {
            host.update(seconds);
            counted();
            Host::Event atHost;
            while (host.poll(atHost)) {
                counted();
                if (atHost.kind == Host::Event::Kind::Join && !refused) {
                    host.refuse(atHost, SAID_NO.data(), SAID_NO.size());
                    refused = true;
                    counted();
                } else if (atHost.kind == Host::Event::Kind::Join) {
                    peer = host.admit(atHost, SAID_WELCOME.data(), SAID_WELCOME.size());
                    counted();
                }
                answered = answered || atHost.kind == Host::Event::Kind::Payload;
                if (atHost.kind == Host::Event::Kind::Message) ++messagesAtHost;
            }
            counted();
            guest.update(seconds);
            counted();
            bool turnedAway = false;
            Guest::Event atGuest;
            while (guest.poll(atGuest)) {
                counted();
                turnedAway = turnedAway || atGuest.kind == Guest::Event::Kind::Refused;
                welcomed   = welcomed || atGuest.kind == Guest::Event::Kind::Welcome;
                if (atGuest.kind == Guest::Event::Kind::Message) ++messagesAtGuest;
                const bool carried = atGuest.kind == Guest::Event::Kind::Payload && !atGuest.bytes.empty();
                if (carried && !refusedPayload) {
                    guest.refusePayload();
                    refusedPayload = true;
                    counted();
                }
            }
            counted();
            if (turnedAway) {
                REQUIRE(guest.connect(at, PROTOCOL, SAID_HELLO.data(), SAID_HELLO.size()));
                counted();
            }
            return true;
        };
        WAIT_FOR(frame(FRAME) && welcomed && answered);

        host.setTimeout(peer, Vkm::Network::TIMEOUT_SECONDS);
        counted();
        host.link(peer);
        counted();
        CHECK(host.nextSequence(peer) != 0);
        counted();
        guest.link();
        counted();
        CHECK(guest.nextSequence() != 0);
        counted();
        CHECK(host.isOpen());
        counted();
        CHECK(guest.isOpen());
        counted();
        const Bytes said    = {1};
        const Bytes payload = {2};
        REQUIRE(host.say(peer, said.data(), said.size()));
        counted();
        REQUIRE(guest.say(said.data(), said.size()));
        counted();
        REQUIRE(host.send(peer, payload.data(), payload.size()));
        counted();
        REQUIRE(guest.send(payload.data(), payload.size()));
        counted();
        WAIT_FOR(frame(FRAME) && refusedPayload && messagesAtHost > 0 && messagesAtGuest > 0);

        // Nothing is sent for KEEPALIVE_SECONDS, so each end sends a keep-alive, which takes a number.
        const uint16_t hostNext = host.nextSequence(peer);
        counted();
        const uint16_t guestNext = guest.nextSequence();
        counted();
        frame(KEEPALIVE_SECONDS);
        const uint16_t hostAfter = host.nextSequence(peer);
        counted();
        const uint16_t guestAfter = guest.nextSequence();
        counted();
        CHECK(hostAfter == static_cast<uint16_t>(hostNext + 1));
        CHECK(guestAfter == static_cast<uint16_t>(guestNext + 1));

        host.drop(peer);
        counted();
        guest.leave();
        counted();
        host.close();
        counted();
    }
    counted();
    CHECK(leftRunning == 0u);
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

TEST("each end's link has a round trip and counts the packets that were lost") {
    Ends   ends;
    Relay  relay(ends.host.localPort());
    // Every fourth Data is lost, in each direction. A packet counts as missed once a later one is carried.
    struct Way {
        size_t data    = 0;
        size_t carried = 0;
        size_t lost    = 0;  ///< Since the last one that was carried.
        size_t missed  = 0;
    };
    Way upward;
    Way downward;
    relay.carry = [&](bool up, Bytes& bytes) {
        Way& way = up ? upward : downward;
        if (bytes[3] == DATA && ++way.data % 4 == 0) {
            ++way.lost;
            return false;
        }
        if (bytes[3] == WELCOME || bytes[3] == DATA || bytes[3] == GOODBYE) {
            ++way.carried;
            way.missed += std::exchange(way.lost, 0);
        }
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.joined());

    const Bytes tick = {1};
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
    CHECK(upward.missed > 0u);
    CHECK(ends.host.link(ends.peer).packetsTaken == upward.carried);
    CHECK(ends.host.link(ends.peer).packetsMissed == upward.missed);
    CHECK(ends.guest.link().packetsTaken == downward.carried);
    CHECK(ends.guest.link().packetsMissed == downward.missed);
}

TEST("a link's round trip is zero until one is timed, and then follows each new one") {
    Ends ends;
    const Vkm::Network::Link none = ends.guest.link();
    CHECK(none.roundTrip == 0.0f);
    CHECK(none.roundTripVariation == 0.0f);
    CHECK(none.packetsTaken == 0u);
    CHECK(none.packetsMissed == 0u);
    ends.connect();
    WAIT_FOR(ends.frame() && ends.welcomed());
    // The Welcome acknowledges nothing, and the host has not yet heard the answer to it.
    for (const Vkm::Network::Link& link : {ends.host.link(ends.peer), ends.guest.link()}) {
        CHECK(link.roundTrip == 0.0f);
        CHECK(link.roundTripVariation == 0.0f);
    }
    WAIT_FOR(ends.frame() && ends.joined());

    // The guest's round trip is the update between its send and the poll that hears the host's answer.
    const Bytes tick = {1};
    const auto trip = [&](float seconds) {
        const size_t atGuest = ends.payloadsAtGuest().size();
        REQUIRE(ends.guest.send(tick.data(), tick.size()));
        ends.guest.update(seconds);
        land();
        ends.pollHost(0.0f);
        REQUIRE(ends.host.send(ends.peer, tick.data(), tick.size()));
        land();
        ends.pollGuest(0.0f);
        REQUIRE(ends.payloadsAtGuest().size() > atGuest);
    };
    trip(0.1f);
    CHECK_NEAR(ends.guest.link().roundTrip, 0.1f, 1e-6f);
    CHECK_NEAR(ends.guest.link().roundTripVariation, 0.05f, 1e-6f);
    trip(0.3f);
    CHECK_NEAR(ends.guest.link().roundTrip, 0.125f, 1e-6f);
    CHECK_NEAR(ends.guest.link().roundTripVariation, 0.0875f, 1e-6f);
}

TEST("a datagram that waits in the socket is read before its sender is given up on") {
    // One end alone is polled until its last update before the time-out. The next one would pass it, but finds the packet first.
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        const Bytes up = {1};
        REQUIRE(ends.guest.send(up.data(), up.size()));
        land();
        ends.pollHost(KEEPALIVE_SECONDS);
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(ends.payloadsAtHost() == std::vector<Bytes>{up});
    }
    {
        Ends ends;
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollGuest(0.2f);
        const Bytes down = {2};
        REQUIRE(ends.host.send(ends.peer, down.data(), down.size()));
        land();
        ends.pollGuest(KEEPALIVE_SECONDS);
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
        CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{down});
    }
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

TEST("opening or connecting again says goodbye first and gives a peer a new id") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    const PeerId first = ends.peer;

    ends.connect();
    WAIT_FOR(ends.frame() && ends.count(Host::Event::Kind::Leave) > 0 && ends.count(Guest::Event::Kind::Welcome) == 2u);
    for (const auto& e : ends.atHost) {
        if (e.kind != Host::Event::Kind::Leave) continue;
        CHECK(e.peer == first);
        CHECK(e.ending == Ending::Goodbye);
    }
    const PeerId second = ends.peer;
    CHECK(second != first);

    REQUIRE(ends.host.open(0, PROTOCOL));
    WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Leave) > 0);
    CHECK(ends.atGuest.back().ending == Ending::Goodbye);

    ends.connect();
    WAIT_FOR(ends.frame() && ends.count(Guest::Event::Kind::Welcome) == 3u);
    CHECK(ends.peer != first);
    CHECK(ends.peer != second);
}

TEST("before its Welcome a guest takes a Goodbye but no Data, and after it no Challenge or Refuse") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const uint64_t seat = 0x7777;
    {
        Guest guest;
        const Address at = connectChallenged(raw, guest, seat);
        REQUIRE(at);
        const Bytes goodbye = datagram(GOODBYE, seat, connectedBody(1));
        REQUIRE(raw.send(at, goodbye.data(), goodbye.size()));
        const std::vector<Guest::Event> events = eventsOf(guest);
        REQUIRE(events.size() == 1u);
        CHECK(events.front().kind == Guest::Event::Kind::Leave);
        CHECK(events.front().ending == Ending::Goodbye);
        CHECK(!guest.isOpen());
    }

    Guest guest;
    const Address at = connectChallenged(raw, guest, seat);
    REQUIRE(at);
    const Bytes early = datagram(DATA, seat, connectedBody(1, {7}));
    REQUIRE(raw.send(at, early.data(), early.size()));
    CHECK(eventsOf(guest).empty());

    const Bytes welcome = datagram(WELCOME, seat, connectedBody(2, SAID_WELCOME));
    REQUIRE(raw.send(at, welcome.data(), welcome.size()));
    const std::vector<Guest::Event> welcomed = eventsOf(guest);
    REQUIRE(welcomed.size() == 1u);
    CHECK(welcomed.front().kind == Guest::Event::Kind::Welcome);
    CHECK(welcomed.front().bytes == SAID_WELCOME);

    // Both carry the token the guest holds.
    const Bytes refuse = datagram(REFUSE, seat, {static_cast<uint8_t>(Refusal::Host)});
    sendChallenge(raw, at, seat, 0x8888);
    REQUIRE(raw.send(at, refuse.data(), refuse.size()));
    CHECK(eventsOf(guest).empty());
    CHECK(guest.isOpen());
    for (Bytes next = receiveNext(raw); !next.empty(); next = receiveNext(raw)) CHECK(next[3] != HELLO);
}

TEST("a Hello that comes twice gives one Join and two Welcomes") {
    Ends ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host   = loopback(ends.host.localPort());
    const Bytes   proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));
    REQUIRE(raw.send(host, proven.data(), proven.size()));
    REQUIRE(raw.send(host, proven.data(), proven.size()));

    land();
    ends.pollHost(0.0f);
    std::vector<uint8_t> kinds;
    for (Bytes next = receiveNext(raw); !next.empty(); next = receiveNext(raw)) kinds.push_back(next[3]);
    CHECK(kinds == (std::vector<uint8_t>{WELCOME, WELCOME}));
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
}

TEST("a host takes a token from the window before and challenges an older one again") {
    Ends      ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const float window = static_cast<float>(JoinCookie::WINDOW_SECONDS);
    ends.host.update(window);
    const uint64_t token = ends.tokenFor(raw);
    ends.host.update(window);
    const Host::Event join = ends.joinOf(raw, token);
    REQUIRE(ends.host.admit(join, nullptr, 0) != NO_PEER);
    const Bytes welcome = receiveNext(raw);
    REQUIRE(welcome.size() >= 12u);
    CHECK(welcome[3] == WELCOME);
    CHECK(tokenOf(welcome) == token);

    // Two windows old.
    UdpSocket late;
    REQUIRE(late.open(0));
    const uint64_t old = ends.tokenFor(late);
    ends.host.update(2 * window);
    const Bytes stale = datagram(HELLO, old, helloBody(PROTOCOL));
    REQUIRE(late.send(loopback(ends.host.localPort()), stale.data(), stale.size()));
    const Bytes again = ends.answer(late);
    REQUIRE(again.size() == 20u);
    CHECK(again[3] == CHALLENGE);
    CHECK(tokenOf(again) != old);
}

TEST("a message is handed on after the payload that came with it") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());

    // The payload's datagram is the first to carry the message.
    const Bytes said    = {3};
    const Bytes payload = {4};
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    REQUIRE(ends.host.say(ends.peer, said.data(), said.size()));
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    WAIT_FOR(ends.frame() && !ends.messagesAtHost().empty() && !ends.messagesAtGuest().empty());

    const auto messageFollows = [&](const auto& events) {
        const auto carrier = std::find_if(events.begin(), events.end(), [&](const auto& e) {
            return e.bytes == payload;
        });
        return carrier != events.end() && carrier + 1 != events.end() && (carrier + 1)->bytes == said;
    };
    CHECK(messageFollows(ends.atHost));
    CHECK(messageFollows(ends.atGuest));
}

TEST("poll() resets the fields of an event that its kind does not use") {
    using HostKind  = Host::Event::Kind;
    using GuestKind = Guest::Event::Kind;
    Ends ends;

    // One event per end, reused by every poll. A copy is kept after each.
    Host::Event                                hostEvent;
    Guest::Event                               guestEvent;
    std::vector<std::pair<Host::Event, bool>>  atHost;
    std::vector<std::pair<Guest::Event, bool>> atGuest;
    const auto pollHost = [&](float seconds) {
        ends.host.update(seconds);
        for (bool more = true; more;) {
            more = ends.host.poll(hostEvent);
            atHost.emplace_back(hostEvent, more);
            if (more && hostEvent.kind == HostKind::Join) {
                ends.peer = ends.host.admit(hostEvent, SAID_WELCOME.data(), SAID_WELCOME.size());
            }
        }
    };
    const auto pollGuest = [&](float seconds) {
        ends.guest.update(seconds);
        for (bool more = true; more;) {
            more = ends.guest.poll(guestEvent);
            atGuest.emplace_back(guestEvent, more);
        }
    };
    const auto handedOn = [](const auto& polls, auto kind) {
        return std::count_if(polls.begin(), polls.end(), [&](const auto& p) {
            return p.second && p.first.kind == kind;
        });
    };
    const auto hostSaw  = [&](HostKind kind) { return handedOn(atHost, kind); };
    const auto guestSaw = [&](GuestKind kind) { return handedOn(atGuest, kind); };
    const auto frame = [&] {
        land();
        pollHost(FRAME);
        land();
        pollGuest(FRAME);
        return true;
    };

    // A Join, a payload and a Welcome all follow a Refused.
    ends.connect(loopback(ends.host.localPort()), PROTOCOL + 1);
    WAIT_FOR(frame() && guestSaw(GuestKind::Refused) == 1);
    ends.connect();
    WAIT_FOR(frame() && guestSaw(GuestKind::Welcome) == 1 && hostSaw(HostKind::Payload) == 1);

    // A message follows a payload that acknowledges something.
    const Bytes said    = {9};
    const Bytes payload = {8};
    REQUIRE(ends.host.say(ends.peer, said.data(), said.size()));
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    WAIT_FOR(frame() && guestSaw(GuestKind::Message) == 1 && hostSaw(HostKind::Message) == 1);

    // A Join and a Welcome follow a Leave for silence.
    const float step = KEEPALIVE_SECONDS;
    for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, step) && guestSaw(GuestKind::Leave) == 0; ++i) pollGuest(step);
    // The first poll takes the keep-alives that the guest sent while it was polled alone.
    for (int i = 0; i <= updatesPast(TIMEOUT_SECONDS, step) && hostSaw(HostKind::Leave) == 0; ++i) pollHost(step);
    REQUIRE(guestSaw(GuestKind::Leave) == 1);
    REQUIRE(hostSaw(HostKind::Leave) == 1);
    ends.connect();
    WAIT_FOR(frame() && guestSaw(GuestKind::Welcome) == 2 && hostSaw(HostKind::Join) == 2);

    // A Leave follows a Payload, and its Goodbye acknowledges one.
    const auto took = [&](const auto& polls, auto kind) {
        return std::count_if(polls.begin(), polls.end(), [&](const auto& p) {
            return p.second && p.first.kind == kind && p.first.bytes == payload;
        });
    };
    WAIT_FOR(frame() && ends.host.nextSequence(ends.peer) != 0);
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    WAIT_FOR(frame() && took(atGuest, GuestKind::Payload) == 2);
    ends.guest.leave();
    WAIT_FOR(frame() && hostSaw(HostKind::Leave) == 2);
    ends.connect();
    WAIT_FOR(frame() && guestSaw(GuestKind::Welcome) == 3 && ends.host.nextSequence(ends.peer) != 0);
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    WAIT_FOR(frame() && took(atHost, HostKind::Payload) == 2);
    ends.host.drop(ends.peer);
    WAIT_FOR(frame() && guestSaw(GuestKind::Leave) == 2);

    // A second Welcome, which only a host that breaks the protocol sends. The poll that reads it hands on nothing.
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address at = connectChallenged(raw, ends.guest, 0x7777);
    REQUIRE(at);
    const Bytes welcome = datagram(WELCOME, 0x7777, connectedBody(2));
    REQUIRE(raw.send(at, welcome.data(), welcome.size()));
    land();
    pollGuest(0.0f);
    const Bytes reply = receiveNext(raw);
    REQUIRE(reply.size() >= 14u);
    REQUIRE(reply[3] == DATA);
    Bytes again = datagram(WELCOME, 0x7777, connectedBody(3));
    writeLittleEndian(&again[14], readLittleEndian<uint16_t>(&reply[12]));
    REQUIRE(raw.send(at, again.data(), again.size()));
    // The first datagram that acknowledges the answer, so a timed round trip shows that it was taken.
    land();
    pollGuest(FRAME);
    REQUIRE(ends.guest.link().roundTrip > 0.0f);
    REQUIRE(guestSaw(GuestKind::Welcome) == 4);

    const auto asNew = [](const auto& polled) { return unusedAsNew(polled.first, polled.second); };
    CHECK(std::all_of(atHost.begin(), atHost.end(), asNew));
    CHECK(std::all_of(atGuest.begin(), atGuest.end(), asNew));
}

TEST("an end whose backlog is full gives up on nobody, because a datagram may wait behind it") {
    const Bytes tick = {1};
    const Bytes junk = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};
    UdpSocket raw;
    REQUIRE(raw.open(0));
    {
        Ends ends(BACKLOG);
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        for (size_t i = 0; i < BACKLOG; ++i) {
            REQUIRE(raw.send(loopback(ends.host.localPort()), junk.data(), junk.size()));
        }
        REQUIRE(ends.guest.send(tick.data(), tick.size()));
        land();
        ends.atHost.clear();
        ends.pollHost(0.2f);
        CHECK(ends.atHost.empty());
        ends.pollHost(0.2f);
        CHECK(ends.payloadsAtHost() == std::vector<Bytes>{tick});
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
    }
    {
        Ends ends(BACKLOG);
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollGuest(0.2f);
        for (size_t i = 0; i < BACKLOG; ++i) {
            REQUIRE(raw.send(loopback(ends.guest.localPort()), junk.data(), junk.size()));
        }
        REQUIRE(ends.host.send(ends.peer, tick.data(), tick.size()));
        land();
        ends.atGuest.clear();
        ends.pollGuest(0.2f);
        CHECK(ends.atGuest.empty());
        ends.pollGuest(0.2f);
        CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{tick});
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
    }
}

TEST("an end whose backlog is full still sends its keep-alives") {
    const Bytes junk = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Ends ends(BACKLOG);
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    for (const uint16_t port : {ends.host.localPort(), ends.guest.localPort()}) {
        for (size_t i = 0; i < BACKLOG; ++i) REQUIRE(raw.send(loopback(port), junk.data(), junk.size()));
    }
    land();
    const uint16_t fromHost  = ends.host.nextSequence(ends.peer);
    const uint16_t fromGuest = ends.guest.nextSequence();
    ends.pollHost(KEEPALIVE_SECONDS);
    ends.pollGuest(KEEPALIVE_SECONDS);
    CHECK(ends.host.nextSequence(ends.peer) == fromHost + 1);
    CHECK(ends.guest.nextSequence() == fromGuest + 1);
}

TEST("an end whose read fails gives up on nobody and reads on, because a datagram may wait behind it") {
#if defined(_WIN32)
    Vkm::Test::skip("the test fails a read by an ICMP error, which a Windows socket does not report");
#else
    const Bytes tick = {1};
    const Bytes lost = {2};
    // The other end's socket is closed under it, so that a send there draws a "port unreachable", which fails the reader's next read.
    const auto failNextRead = [](int reader, int closed, const std::function<void()>& sendThere) {
        const int on = 1;
        REQUIRE(::setsockopt(reader, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)) == 0);
        REQUIRE(::dup2(STDERR_FILENO, closed) == closed);
        sendThere();
        land();
    };
    {
        const int hostSocket = lowestFreeDescriptor();
        Ends      ends(BACKLOG);
        const int guestSocket = lowestFreeDescriptor();
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        REQUIRE(ends.guest.send(tick.data(), tick.size()));
        land();
        failNextRead(hostSocket, guestSocket, [&] { REQUIRE(ends.host.send(ends.peer, lost.data(), lost.size())); });
        ends.atHost.clear();
        ends.pollHost(0.2f);
        CHECK(ends.payloadsAtHost() == std::vector<Bytes>{tick});
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(Vkm::Test::countInLog("A UDP read failed") == 1);
    }
    {
        const int hostSocket = lowestFreeDescriptor();
        Ends      ends(BACKLOG);
        const int guestSocket = lowestFreeDescriptor();
        ends.connect();
        WAIT_FOR(ends.frame() && ends.joined());
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollGuest(0.2f);
        REQUIRE(ends.host.send(ends.peer, tick.data(), tick.size()));
        land();
        failNextRead(guestSocket, hostSocket, [&] { REQUIRE(ends.guest.send(lost.data(), lost.size())); });
        ends.atGuest.clear();
        ends.pollGuest(0.2f);
        CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{tick});
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
        CHECK(Vkm::Test::countInLog("A UDP read failed") == 2);
    }
#endif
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

TEST("an end whose socket cannot open answers false and stays closed") {
    UdpSocket holder;
    REQUIRE(holder.open(0));
    Host host;
    CHECK(!host.open(holder.localPort(), PROTOCOL));
    CHECK(!host.isOpen());
    CHECK(host.localPort() == 0u);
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
    Guest guest;
    const bool connected = guest.connect(loopback(holder.localPort()), PROTOCOL, nullptr, 0);
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &before) == 0);
    CHECK(!connected);
    CHECK(!guest.isOpen());
    CHECK(guest.localPort() == 0u);
#endif
}

TEST("say() refuses a message that is empty, too long or past the 32767 that can wait") {
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    const Bytes one = {1};
    const Bytes tooLong(Vkm::Network::MAX_MESSAGE_BYTES + 1, 7);
    CHECK(!ends.guest.say(one.data(), 0));
    CHECK(!ends.host.say(ends.peer, one.data(), 0));
    CHECK(!ends.guest.say(tooLong.data(), tooLong.size()));
    CHECK(!ends.host.say(ends.peer, tooLong.data(), tooLong.size()));
    for (size_t i = 0; i < 32767; ++i) {
        REQUIRE(ends.guest.say(one.data(), one.size()));
        REQUIRE(ends.host.say(ends.peer, one.data(), one.size()));
    }
    CHECK(!ends.guest.say(one.data(), one.size()));
    CHECK(!ends.host.say(ends.peer, one.data(), one.size()));
}

TEST("a datagram of the wrong kind or from the wrong address is dropped, even with the right token") {
    Ends     ends;
    Relay    relay(ends.host.localPort());
    uint64_t seat = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up && bytes.size() >= 12u && bytes[3] == DATA) seat = tokenOf(bytes);
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.joined() && seat != 0);

    // An end that took one of these would refuse every real datagram after it.
    const Bytes body = connectedBody(30000, {9});
    for (const uint8_t kind : {CHALLENGE, REFUSE, WELCOME, uint8_t{7}}) {
        const Bytes forged = datagram(kind, seat, body);
        relay.back.send(relay.host, forged.data(), forged.size());
    }
    for (const uint8_t kind : {HELLO, uint8_t{7}}) {
        const Bytes forged = datagram(kind, seat, body);
        relay.front.send(relay.guest, forged.data(), forged.size());
    }
    UdpSocket elsewhere;
    REQUIRE(elsewhere.open(0));
    const Bytes data = datagram(DATA, seat, body);
    REQUIRE(elsewhere.send(relay.host, data.data(), data.size()));

    const size_t atHost  = ends.payloadsAtHost().size();
    const size_t atGuest = ends.payloadsAtGuest().size();
    const Bytes up   = {1};
    const Bytes down = {2};
    const auto sendEach = [&] {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        relay.pump();
    };
    const auto threeMore = [&] {
        return ends.payloadsAtHost().size() >= atHost + 3 && ends.payloadsAtGuest().size() >= atGuest + 3;
    };
    WAIT_FOR(ends.frame(FRAME, sendEach) && threeMore());
    const Bytes nine = {9};
    for (const Bytes& payload : ends.payloadsAtHost()) CHECK(payload != nine);
    for (const Bytes& payload : ends.payloadsAtGuest()) CHECK(payload != nine);
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);
}

TEST("a guest that leaves before its Welcome arrives is gone at the host at once") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    relay.carry = [](bool up, Bytes& bytes) { return up || bytes.size() < 4u || bytes[3] != WELCOME; };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    WAIT_FOR(ends.frame(FRAME, pump) && ends.peer != NO_PEER);
    ends.guest.leave();
    WAIT_FOR(ends.frame(FRAME, pump) && ends.count(Host::Event::Kind::Leave) > 0);
    CHECK(ends.atHost.back().peer == ends.peer);
    CHECK(ends.atHost.back().ending == Ending::Goodbye);
}

TEST("a guest takes the newest Challenge but answers at once only the first in HELLO_SECONDS") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    const Address at = connectChallenged(raw, guest, 0x1111);
    REQUIRE(at);

    // Both come from another address within HELLO_SECONDS, so neither is answered at once.
    UdpSocket other;
    REQUIRE(other.open(0));
    sendChallenge(other, at, 0x1111, 0x2222);
    eventsOf(guest);
    guest.update(Guest::HELLO_SECONDS * 0.9f);
    sendChallenge(other, at, 0x2222, 0x2323);
    eventsOf(guest);
    CHECK(receiveAll(other) == 0u);
    CHECK(receiveAll(raw) == 0u);

    // The Hello that falls due carries the newest token, to the address it came from.
    guest.update(Guest::HELLO_SECONDS);
    Guest::Event event;
    while (guest.poll(event)) {}
    const Bytes next = receiveNext(other);
    REQUIRE(next.size() >= 12u);
    CHECK(next[3] == HELLO);
    CHECK(tokenOf(next) == 0x2323u);

    CHECK(answersChallenge(other, guest, at, 0x2323, 0x3333));

    // A connect starts over.
    CHECK(connectChallenged(raw, guest, 0x4444));
}

TEST("an acknowledgement never names a send that was refused") {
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
    for (const uint16_t sequence : acknowledgedIn(ends.atHost)) {
        CHECK(std::find(refusedAtHost.begin(), refusedAtHost.end(), sequence) == refusedAtHost.end());
    }
    for (const uint16_t sequence : acknowledgedIn(ends.atGuest)) {
        CHECK(std::find(refusedAtGuest.begin(), refusedAtGuest.end(), sequence) == refusedAtGuest.end());
    }
}

TEST("a message that arrives in an old datagram and again in a new one is handed on once") {
    for (const bool up : {true, false}) {
        Ends  ends;
        Relay relay(ends.host.localPort());
        Bytes held;
        bool holding = false;
        relay.carry = [&](bool goingUp, Bytes& bytes) {
            if (!holding || goingUp != up || bytes[3] != DATA) return true;
            held    = bytes;
            holding = false;
            return false;
        };
        ends.connect(relay.address());
        const auto pump = [&] { relay.pump(); };
        WAIT_FOR(ends.frame(FRAME, pump) && ends.joined());

        const auto say = [&](const Bytes& bytes) {
            if (up) return ends.guest.say(bytes.data(), bytes.size());
            return ends.host.say(ends.peer, bytes.data(), bytes.size());
        };
        const auto send = [&](const Bytes& bytes) {
            if (up) return ends.guest.send(bytes.data(), bytes.size());
            return ends.host.send(ends.peer, bytes.data(), bytes.size());
        };
        const auto payloads = [&] { return up ? ends.payloadsAtHost() : ends.payloadsAtGuest(); };
        const auto messages = [&] { return up ? ends.messagesAtHost() : ends.messagesAtGuest(); };

        // The first datagram carries the message and is held back. The second is full, so it has no room for the message, and it is taken first.
        const Bytes said  = {8};
        const Bytes small = {1};
        const Bytes most(MAX_PAYLOAD, 2);
        holding = true;
        REQUIRE(say(said));
        REQUIRE(send(small));
        WAIT_FOR(ends.frame(FRAME, pump) && !held.empty());
        REQUIRE(send(most));
        WAIT_FOR(ends.frame(FRAME, pump) && !payloads().empty());
        REQUIRE(messages().empty());

        // The old datagram arrives, then a new one that carries the message again. Both wait in the socket, and the inbox takes the message from the old one.
        if (up) REQUIRE(relay.back.send(relay.host, held.data(), held.size()));
        else REQUIRE(relay.front.send(relay.guest, held.data(), held.size()));
        REQUIRE(send(small));
        land();
        relay.pump();
        land();
        if (up) ends.pollHost(0.0f);
        else ends.pollGuest(0.0f);
        CHECK(messages() == std::vector<Bytes>{said});
    }
}

TEST("a host sends keep-alives and goodbyes to every one of its guests") {
    Two two;
    // These frames go past the time-out, so only keep-alives hold the peers.
    for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) two.frame(0.2f);
    CHECK(two.ends.count(Host::Event::Kind::Leave) == 0u);
    CHECK(two.ends.count(Guest::Event::Kind::Leave) == 0u);
    CHECK(two.leavesAtSecond() == 0u);

    two.ends.host.close();
    two.frame(FRAME);
    REQUIRE(two.ends.count(Guest::Event::Kind::Leave) == 1u);
    REQUIRE(two.leavesAtSecond() == 1u);
    CHECK(two.ends.atGuest.back().ending == Ending::Goodbye);
    CHECK(two.atSecond.back().ending == Ending::Goodbye);
}

TEST("a drop of one guest loses no message of another") {
    Two two;
    const std::vector<Bytes> said = {{1}, {2}};
    const Bytes payload = {3};
    for (const Bytes& message : said) REQUIRE(two.ends.guest.say(message.data(), message.size()));
    REQUIRE(two.ends.guest.send(payload.data(), payload.size()));

    // Drop the second guest after the first one's payload and before its messages.
    bool dropped = false;
    std::vector<Bytes> messages;
    Host::Event event;
    land();
    two.ends.host.update(0.0f);
    while (two.ends.host.poll(event)) {
        if (event.kind == Host::Event::Kind::Payload && event.bytes == payload && !dropped) {
            two.ends.host.drop(two.other);
            dropped = true;
        }
        if (event.kind == Host::Event::Kind::Message) {
            CHECK(event.peer == two.first);
            messages.push_back(event.bytes);
        }
    }
    CHECK(dropped);
    CHECK(messages == said);
}

TEST("an update by the largest finite time leaves the connection, its link and the token's clock working") {
    const float most = std::numeric_limits<float>::max();
    Ends ends;
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());
    // Updated twice before a poll, so the time since the last packet is more than a float can hold.
    ends.host.update(most);
    ends.guest.update(most);
    ends.frame(most);
    const Bytes one = {1};
    REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
    REQUIRE(ends.guest.send(one.data(), one.size()));
    const auto took = [&](const std::vector<Bytes>& payloads) {
        return std::count(payloads.begin(), payloads.end(), one) > 0;
    };
    WAIT_FOR(ends.frame() && took(ends.payloadsAtHost()) && took(ends.payloadsAtGuest()));
    CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
    CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
    for (const Vkm::Network::Link& link : {ends.host.link(ends.peer), ends.guest.link()}) {
        CHECK(std::isfinite(link.roundTrip));
        CHECK(std::isfinite(link.roundTripVariation));
    }

    UdpSocket raw;
    REQUIRE(raw.open(0));
    const uint64_t token = ends.tokenFor(raw);
    ends.host.update(static_cast<float>(2 * JoinCookie::WINDOW_SECONDS));
    const Bytes stale = datagram(HELLO, token, helloBody(PROTOCOL));
    REQUIRE(raw.send(loopback(ends.host.localPort()), stale.data(), stale.size()));
    const Bytes again = ends.answer(raw);
    REQUIRE(again.size() == 20u);
    CHECK(again[3] == CHALLENGE);
}

TEST("the endpoint tests can tell an infinity from a number even under -ffast-math") {
    // Read at run time. Under -ffinite-math-only, the check would give the opposite answer.
    volatile float infinity = std::numeric_limits<float>::infinity();
    CHECK(!std::isfinite(infinity));
}

TEST("send() answers false when the socket cannot send, and the socket logs it") {
#if defined(_WIN32)
    Vkm::Test::skip("the test puts a file under a socket's descriptor, which a Windows socket has not");
#else
    const int hostAt = lowestFreeDescriptor();
    Ends      ends;
    const int guestAt = lowestFreeDescriptor();
    ends.connect();
    WAIT_FOR(ends.frame() && ends.joined());

    // The descriptors now name no socket.
    const Bytes one = {1};
    REQUIRE(::dup2(STDERR_FILENO, hostAt) == hostAt);
    CHECK(!ends.host.send(ends.peer, one.data(), one.size()));
    REQUIRE(::dup2(STDERR_FILENO, guestAt) == guestAt);
    CHECK(!ends.guest.send(one.data(), one.size()));
    CHECK(Vkm::Test::countInLog("A UDP send to") == 2);
#endif
}
