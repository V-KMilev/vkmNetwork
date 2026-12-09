// Host and Guest on the loopback: the join, the token on every datagram, payloads and messages either way, goodbye, time-outs and the read bound.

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
    #include <sys/resource.h>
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
using Vkm::Network::Ending;
using Vkm::Network::Guest;
using Vkm::Network::Host;
using Vkm::Network::JoinCookie;
using Vkm::Network::KEEPALIVE_SECONDS;
using Vkm::Network::MAX_PAYLOAD;
using Vkm::Network::MAX_READS_PER_UPDATE;
using Vkm::Network::MAX_SILENCE_PER_UPDATE;
using Vkm::Network::NO_PEER;
using Vkm::Network::PeerId;
using Vkm::Network::Refusal;
using Vkm::Network::TIMEOUT_SECONDS;
using Vkm::Network::UdpSocket;
using Vkm::Network::readLittleEndian;
using Vkm::Network::writeLittleEndian;

using Bytes = std::vector<uint8_t>;

constexpr uint32_t PROTOCOL = 7;
constexpr float    FRAME    = 0.01f;  ///< Seconds a frame hands both ends' update.

// The loopback hands a datagram over as it is sent: these are margins, for a stalled machine.
constexpr int ARRIVAL_MS = 2000;  ///< How long a test waits, a millisecond at a time, for what it expects to arrive, before it fails.
constexpr int QUIET_MS   = 20;    ///< How long a test listens to show that nothing arrives, or lets what it sent land where nothing it could wait on shows it has.

// The update, @p step seconds each, at which silence passes @p seconds: each counts whole, being at most MAX_SILENCE_PER_UPDATE, and they add up in double, as an end counts them.
int updatesPast(double seconds, float step) {
    REQUIRE(step <= MAX_SILENCE_PER_UPDATE);
    return static_cast<int>(std::floor(seconds / static_cast<double>(step))) + 1;
}

// The datagrams as another build would write them: the prefix every version reads (tag "vn", version, kind, token); the kinds up to the Refuse every version's, the rest this version's.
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

// A Welcome's, Data's or Goodbye's body: the zeros after the sequence acknowledge nothing and carry no messages.
Bytes connectedBody(uint16_t sequence, const Bytes& payload = {}) {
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

Bytes receiveWithin(UdpSocket& socket, Address* from = nullptr) {
    Bytes bytes;
    Address sender;
    for (int i = 0; i < ARRIVAL_MS; ++i) {
        if (socket.receive(bytes, sender)) {
            if (from) *from = sender;
            return bytes;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return {};
}

// Datagrams @p socket takes until @p expected have, then for QUIET_MS more, to show no more come.
size_t receivedOf(UdpSocket& socket, size_t expected) {
    size_t  received = 0;
    Bytes   bytes;
    Address from;
    for (int i = 0, quiet = 0; i < ARRIVAL_MS && quiet < QUIET_MS; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        while (socket.receive(bytes, from)) ++received;
        if (received >= expected) ++quiet;
    }
    return received;
}

// The read bound's worth of datagrams no endpoint takes, from raw to at, in batches a socket holds with room to spare, poll reading each batch before the next.
void spendReads(UdpSocket& raw, const Address& at, const std::function<void()>& poll) {
    const Bytes junk = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};
    for (size_t sent = 0; sent < Vkm::Network::MAX_READS_PER_UPDATE; sent += 64) {
        for (int i = 0; i < 64; ++i) REQUIRE(raw.send(at, junk.data(), junk.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
        poll();
    }
}

struct Ends {
    Host  host;
    Guest guest;

    std::vector<Host::Event>  atHost;
    std::vector<Guest::Event> atGuest;

    bool   admitting = true;     ///< A Join is admitted with SAID_WELCOME, else refused with SAID_NO.
    PeerId peer      = NO_PEER;  ///< The guest's seat, once admitted.

    Ends() { REQUIRE(host.open(0, PROTOCOL)); }

    void connect(const Address& to, uint32_t protocol = PROTOCOL) {
        REQUIRE(guest.connect(to, protocol, SAID_HELLO.data(), SAID_HELLO.size()));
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

    void frame(float seconds = FRAME, const std::function<void()>& between = {}) {
        pollHost(seconds);
        if (between) between();
        pollGuest(seconds);
    }

    // A real millisecond apart, for what is in flight.
    bool until(const std::function<bool()>& done, const std::function<void()>& between = {}, float seconds = FRAME) {
        for (int i = 0; i < ARRIVAL_MS && !done(); ++i) {
            frame(seconds, between);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    }

    // Frames with the clocks still, so nothing falls due: what was sent arrives, and nothing more is sent.
    void listen(const std::function<void()>& between = {}) {
        for (int i = 0; i < QUIET_MS; ++i) {
            frame(0.0f, between);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    bool welcomed() const { return count(Guest::Event::Kind::Welcome) > 0; }

    // Welcomed, and the host has heard so: its sends go from then on.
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

    // Polled as it waits: a datagram sent need not have arrived by the next poll.
    Bytes answer(UdpSocket& raw) {
        Bytes   bytes;
        Address from;
        for (int i = 0; i < ARRIVAL_MS; ++i) {
            pollHost(0.0f);
            if (raw.receive(bytes, from)) return bytes;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return {};
    }

    uint64_t tokenFor(UdpSocket& raw) {
        const Bytes hello = datagram(HELLO, 1, helloBody(PROTOCOL));
        REQUIRE(raw.send(loopback(host.localPort()), hello.data(), hello.size()));
        const Bytes challenge = answer(raw);
        REQUIRE(challenge.size() == 20u);
        return tokenOf(challenge);
    }

    // Left unanswered, for the caller to answer before the next poll.
    Host::Event joinOf(UdpSocket& raw, uint64_t token) {
        const Bytes proven = datagram(HELLO, token, helloBody(PROTOCOL));
        REQUIRE(raw.send(loopback(host.localPort()), proven.data(), proven.size()));
        Host::Event event;
        bool joined = false;
        for (int i = 0; i < ARRIVAL_MS && !joined; ++i) {
            host.update(0.0f);
            while (!joined && host.poll(event)) joined = event.kind == Host::Event::Kind::Join;
            if (!joined) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(joined);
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

// Its clock still, so no Hello falls due: one carrying the token can only be the answer.
bool answersChallenge(UdpSocket& raw, Guest& guest, const Address& at, uint64_t echoed, uint64_t token) {
    sendChallenge(raw, at, echoed, token);
    Guest::Event event;
    Bytes        bytes;
    Address      from;
    for (int i = 0; i < ARRIVAL_MS; ++i) {
        guest.update(0.0f);
        while (guest.poll(event)) {}
        if (raw.receive(bytes, from) && bytes[3] == HELLO && tokenOf(bytes) == token) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// The raw socket stands in for the host. Null when the guest never answers.
Address connectChallenged(UdpSocket& raw, Guest& guest, uint64_t token) {
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    Address at;
    const Bytes hello = receiveWithin(raw, &at);
    REQUIRE(hello.size() >= 12u);
    return answersChallenge(raw, guest, at, tokenOf(hello), token) ? at : Address{};
}

// Its clock still, so nothing falls due: until @p expected have arrived, then for QUIET_MS more, to show no more come.
std::vector<Guest::Event> eventsOf(Guest& guest, size_t expected = 0) {
    std::vector<Guest::Event> events;
    Guest::Event event;
    for (int i = 0, quiet = 0; i < ARRIVAL_MS && quiet < QUIET_MS; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        guest.update(0.0f);
        while (guest.poll(event)) events.push_back(event);
        if (events.size() >= expected) ++quiet;
    }
    return events;
}

// Between a guest and its host: the guest is pointed at its front, and each pump() carries what waits either way, through a filter that may drop, change or hold it. What the guest takes from the front is what the host said, so the test can say things in the host's name, and its back in the guest's.
struct Relay {
    UdpSocket front;
    UdpSocket back;
    Address   host;
    Address   guest;

    std::function<bool(bool up, Bytes& bytes)> carry = [](bool, Bytes&) { return true; };  ///< Whether to carry bytes, going up (to the host) or down; it may change them.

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

// The ids of the threads this process runs, sorted, as Linux lists them in /proc/self/task and Windows in a Toolhelp snapshot; none where neither can be read, as no process runs none.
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

TEST("a guest is challenged, proves its address and is admitted, and each end hands on what the other sends") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.welcomed(); }));
    // The guest answers its Welcome at once: its host hears it with the clocks still, so before any keep-alive.
    REQUIRE(ends.until([&] { return ends.joined(); }, {}, 0.0f));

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
    REQUIRE(ends.until([&] { return !ends.payloadsAtHost().empty() && !ends.payloadsAtGuest().empty(); }));
    CHECK(ends.payloadsAtHost() == std::vector<Bytes>{up});
    CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{down});
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Payload) CHECK(e.peer == ends.peer);
    }
    CHECK(ends.guest.isOpen());
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
}

TEST("a Hello is answered with a Challenge alone until its token comes back: the host keeps nothing and hands on no Join") {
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

    // Another address echoing that token proves nothing: the token is its address's alone.
    UdpSocket other;
    REQUIRE(other.open(0));
    const Bytes stolen = datagram(HELLO, tokenOf(challenge), helloBody(PROTOCOL));
    REQUIRE(other.send(host, stolen.data(), stolen.size()));
    CHECK(ends.answer(other).size() == 20u);
    CHECK(ends.atHost.empty());

    const Bytes proven = datagram(HELLO, tokenOf(challenge), helloBody(PROTOCOL));
    REQUIRE(raw.send(host, proven.data(), proven.size()));
    REQUIRE(ends.until([&] { return !ends.atHost.empty(); }));
    CHECK(ends.atHost.front().kind == Host::Event::Kind::Join);
    CHECK(ends.atHost.front().bytes == SAID_HELLO);
}

TEST("a guest of another protocol, or at another version of the wire, is refused readably once it proves its address, and the host says so once") {
    Ends ends;
    ends.connect(loopback(ends.host.localPort()), PROTOCOL + 1);
    REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Refused) > 0; }));
    CHECK(ends.atGuest.back().refusal == Refusal::Protocol);
    CHECK(ends.atGuest.back().bytes.empty());
    CHECK(!ends.guest.isOpen());
    CHECK(ends.atHost.empty());

    // A build at a later version of the wire: challenged, then refused, by the layouts every version reads.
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
    // Another protocol's byte is 1 at every version.
    CHECK(refusal == datagram(REFUSE, tokenOf(challenge), {1}));
    CHECK(ends.atHost.empty());
    CHECK(Vkm::Test::countInLog("Refusing 127.0.0.1:") == 1);
}

TEST("a host's application refuses a join, saying why, and the guest may ask again, and its Refuse reads alike at every version") {
    Ends ends;
    ends.admitting = false;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Refused) > 0; }));
    CHECK(ends.atGuest.back().refusal == Refusal::Host);
    CHECK(ends.atGuest.back().bytes == SAID_NO);
    CHECK(!ends.guest.isOpen());
    CHECK(ends.guest.localPort() == 0u);

    ends.admitting = true;
    ends.connect();
    CHECK(ends.until([&] { return ends.welcomed(); }));

    // On the wire: the application's byte, 2 at every version, then its reason, one byte of it too.
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const uint64_t token = ends.tokenFor(raw);
    const Host::Event join = ends.joinOf(raw, token);
    const Bytes why = {'!'};
    ends.host.refuse(join, why.data(), why.size());
    CHECK(ends.answer(raw) == datagram(REFUSE, token, {2, '!'}));
}

TEST("the datagrams that open a join read alike at every version: a guest's Hello, and its answer to a Challenge and a Refuse, and each connect draws a new token") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    REQUIRE(guest.connect(loopback(raw.localPort()), 0x01020304, SAID_HELLO.data(), SAID_HELLO.size()));

    Address from;
    const Bytes hello = receiveWithin(raw, &from);
    REQUIRE(hello.size() == 21u);
    CHECK(Bytes(hello.begin(), hello.begin() + 4) == (Bytes{'v', 'n', 1, HELLO}));
    const uint64_t drawn = tokenOf(hello);
    CHECK(drawn != 0u);
    CHECK(Bytes(hello.begin() + 12, hello.end()) == (Bytes{0x04, 0x03, 0x02, 0x01, 'h', 'e', 'l', 'l', 'o'}));

    // A Challenge echoing another token is ignored; one echoing the drawn one is answered at once, with its token.
    Bytes echo(8);
    writeLittleEndian(&echo[0], drawn + 1);
    const Bytes wrong = datagram(CHALLENGE, 0x123456, echo, 9);
    REQUIRE(raw.send(from, wrong.data(), wrong.size()));
    writeLittleEndian(&echo[0], drawn);
    const Bytes right = datagram(CHALLENGE, 0xABCDEF, echo, 9);
    REQUIRE(raw.send(from, right.data(), right.size()));
    Guest::Event event;
    Bytes answer;
    for (int i = 0; i < ARRIVAL_MS && answer.empty(); ++i) {
        guest.update(0.0f);
        while (guest.poll(event)) {}
        Address ignored;
        if (!raw.receive(answer, ignored)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(answer.size() == hello.size());
    CHECK(tokenOf(answer) == 0xABCDEFu);

    // A Refuse at any version, carrying the token held, with a reason this version has no name for: another protocol.
    const Bytes refusal = datagram(REFUSE, 0xABCDEF, {77, 'x'}, 9);
    REQUIRE(raw.send(from, refusal.data(), refusal.size()));
    bool refused = false;
    for (int i = 0; i < ARRIVAL_MS && !refused; ++i) {
        guest.update(0.0f);
        while (!refused && guest.poll(event)) refused = event.kind == Guest::Event::Kind::Refused;
        if (!refused) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(refused);
    CHECK(event.refusal == Refusal::Protocol);
    CHECK(event.bytes == Bytes{'x'});

    // Connected again, speaking another protocol: a forger who saw the first Hello knows nothing of the second.
    REQUIRE(guest.connect(loopback(raw.localPort()), 0x05060708, nullptr, 0));
    const Bytes again = receiveWithin(raw);
    REQUIRE(again.size() == 16u);
    CHECK(tokenOf(again) != 0u);
    CHECK(tokenOf(again) != drawn);
    CHECK(Bytes(again.begin() + 12, again.end()) == (Bytes{0x08, 0x07, 0x06, 0x05}));
}

TEST("a Challenge or a Refuse forged in the host's name, not carrying the token the guest holds, turns no guest away and hands on nothing") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());

    bool forged = false;
    REQUIRE(ends.until([&] { return ends.welcomed(); }, [&] {
        relay.pump();
        if (forged || !relay.guest) return;
        forged = true;
        // A forger who knows both addresses but never saw the Hello: a token of its choosing, guessing what it echoes, then a Refuse carrying it.
        Bytes echo(8, 0x55);
        const Bytes challenge = datagram(CHALLENGE, 0x77, echo);
        const Bytes refusal   = datagram(REFUSE, 0x77, {static_cast<uint8_t>(Refusal::Host)});
        relay.front.send(relay.guest, challenge.data(), challenge.size());
        relay.front.send(relay.guest, refusal.data(), refusal.size());
    }));
    CHECK(forged);
    CHECK(ends.count(Guest::Event::Kind::Refused) == 0u);
    REQUIRE(ends.atGuest.size() == 1u);
    CHECK(ends.atGuest.front().bytes == SAID_WELCOME);
}

TEST("a datagram forged from a peer's address with another token moves nothing, though it is numbered far ahead") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    REQUIRE(ends.until([&] { return ends.welcomed(); }, pump));

    // Numbered 30000, acknowledging nothing; a connection that took it would refuse every real datagram after it.
    Bytes header(10, 0);
    writeLittleEndian(&header[0], uint16_t{30000});
    header.push_back(0);
    const Bytes forged = datagram(DATA, 0x1111, header);
    relay.back.send(relay.host, forged.data(), forged.size());
    relay.front.send(relay.guest, forged.data(), forged.size());

    const Bytes up   = {1};
    const Bytes down = {2};
    REQUIRE(ends.until([&] {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        return ends.payloadsAtHost().size() >= 3 && ends.payloadsAtGuest().size() >= 3;
    }, pump));
    CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
    CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
    // Nor is it handed on: each end's events are the real ones.
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);
    for (const Bytes& payload : ends.payloadsAtHost()) {
        if (!payload.empty()) CHECK(payload == up);
    }
    for (const Bytes& payload : ends.payloadsAtGuest()) CHECK(payload == down);
}

TEST("a lost Welcome is said again to the guest's next Hello, a payload before it is not taken, and the guest is welcomed once") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    int welcomes = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up || bytes[3] != WELCOME) return true;
        return ++welcomes > 1;
    };
    ends.connect(relay.address());
    const Bytes early = {9, 9};
    REQUIRE(ends.until([&] { return ends.welcomed(); }, [&] {
        relay.pump();
        if (ends.peer != NO_PEER) ends.host.send(ends.peer, early.data(), early.size());
    }));
    CHECK(welcomes == 2);
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.atGuest.front().kind == Guest::Event::Kind::Welcome);
    CHECK(ends.atGuest.front().bytes == SAID_WELCOME);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);
}

TEST("an unanswered Hello is said again every HELLO_SECONDS: ten in forty frames of a quarter of it") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    Address from;
    REQUIRE(!receiveWithin(raw, &from).empty());

    // Forty frames of a quarter of HELLO_SECONDS, which sum to it exactly every fourth: ten more.
    int hellos = 0;
    Guest::Event event;
    Bytes   bytes;
    Address ignored;
    for (int frame = 0; frame < 40; ++frame) {
        guest.update(Guest::HELLO_SECONDS / 4);
        while (guest.poll(event)) {}
        while (raw.receive(bytes, ignored)) ++hellos;
    }
    // All said by the last frame; then listened for, as no more falls due.
    for (int i = 0; i < ARRIVAL_MS && hellos < 10; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        while (raw.receive(bytes, ignored)) ++hellos;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
    while (raw.receive(bytes, ignored)) ++hellos;
    CHECK(hellos == 10);
}

TEST("a guest that leaves is gone at the host at once, its id naming nothing after, as is a peer the host drops at the guest, and a host that closes at its guest") {
    {
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.welcomed(); }));
        ends.guest.leave();
        CHECK(ends.guest.localPort() == 0u);
        REQUIRE(ends.until([&] { return ends.count(Host::Event::Kind::Leave) > 0; }));
        CHECK(ends.atHost.back().peer == ends.peer);
        CHECK(ends.atHost.back().ending == Ending::Goodbye);
        // No second Leave once its silence would have ended a seat.
        for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        CHECK(ends.count(Host::Event::Kind::Leave) == 1u);
    }
    {
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.welcomed(); }));
        ends.host.drop(ends.peer);
        REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Leave) > 0; }));
        CHECK(ends.atGuest.back().ending == Ending::Goodbye);
        CHECK(!ends.guest.isOpen());
        CHECK(ends.guest.localPort() == 0u);
        for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
    }
    {
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.welcomed(); }));
        CHECK(ends.host.isOpen());
        ends.host.close();
        CHECK(!ends.host.isOpen());
        CHECK(ends.host.localPort() == 0u);
        REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Leave) > 0; }));
        CHECK(ends.atGuest.back().ending == Ending::Goodbye);
    }
}

TEST("silence past the time-out ends a connection at either end, and a join nothing answers, a time-out of its own allows a busy peer more and TIMEOUT_SECONDS again, an idle one stays, and an update counts at most MAX_SILENCE_PER_UPDATE of silence") {
    // Every end waits on the other: frames of a fifth of a second, under the most silence one update adds.
    const float step    = 0.2f;
    const int   timeout = updatesPast(TIMEOUT_SECONDS, step);
    // The update at which an end hands on its first Leave, polled by step until two past @p edge.
    const auto leaveAt = [&](const std::function<void()>& poll, const std::function<bool()>& left, int edge) {
        for (int i = 1; i <= edge + 2; ++i) {
            poll();
            if (left()) return i;
        }
        return 0;
    };
    {
        // The guest says nothing from the update it was heard at: its host's silence starts there.
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.joined(); }));
        const float busy = 2 * TIMEOUT_SECONDS;
        ends.host.setTimeout(ends.peer, busy);
        const int edge = updatesPast(busy, step);
        CHECK(leaveAt([&] { ends.pollHost(step); }, [&] { return ends.count(Host::Event::Kind::Leave) > 0; }, edge) == edge);
        CHECK(ends.atHost.back().ending == Ending::Silence);
    }
    {
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.joined(); }));
        ends.host.setTimeout(ends.peer, 2 * TIMEOUT_SECONDS);
        ends.host.setTimeout(ends.peer, TIMEOUT_SECONDS);
        CHECK(leaveAt([&] { ends.pollHost(step); }, [&] { return ends.count(Host::Event::Kind::Leave) > 0; }, timeout) == timeout);
    }
    {
        // The host says nothing from the Welcome, which the guest took at the update it was welcomed by.
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.welcomed(); }));
        CHECK(leaveAt([&] { ends.pollGuest(step); }, [&] { return ends.count(Guest::Event::Kind::Leave) > 0; }, timeout) == timeout);
        CHECK(ends.atGuest.back().ending == Ending::Silence);
        CHECK(!ends.guest.isOpen());
        CHECK(ends.guest.localPort() == 0u);
    }
    {
        // A guest with no host gives up as one whose host went silent.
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
        // A guest challenged and proven, whose Join its host never answers, gives up the same.
        Ends ends;
        ends.connect();
        Host::Event event;
        size_t joins = 0;
        const auto unanswered = [&] {
            ends.host.update(step);
            while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
            ends.pollGuest(step);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        CHECK(leaveAt(unanswered, [&] { return ends.count(Guest::Event::Kind::Leave) > 0; }, timeout) == timeout);
        CHECK(joins > 1u);
        CHECK(ends.atGuest.back().ending == Ending::Silence);
    }
    {
        // Neither application sends: each end's keep-alive holds the other, one each KEEPALIVE_SECONDS, the last perhaps on its way, over four time-outs.
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.welcomed(); }));
        const int frames = updatesPast(4 * TIMEOUT_SECONDS, step);
        for (int i = 0; i < frames; ++i) {
            ends.frame(step);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
        CHECK(ends.count(Guest::Event::Kind::Payload) + 1 >= static_cast<size_t>(frames / updatesPast(KEEPALIVE_SECONDS, step)));
        CHECK(ends.payloadsAtGuest().empty());
    }
    {
        // Frames of half a second: an unwelcomed guest, and a seated peer at its host, each give up at update TIMEOUT_SECONDS / MAX_SILENCE_PER_UPDATE + 1, where counting each update's whole seconds would end them at the eleventh.
        const float half    = 0.5f;
        const int   updates = static_cast<int>(
            Vkm::Network::TIMEOUT_SECONDS / Vkm::Network::MAX_SILENCE_PER_UPDATE
        ) + 1;
        UdpSocket nobody;
        REQUIRE(nobody.open(0));
        Guest guest;
        REQUIRE(guest.connect(loopback(nobody.localPort()), PROTOCOL, nullptr, 0));
        Guest::Event event;
        int leftAt = 0;
        for (int i = 1; i <= 2 * updates && leftAt == 0; ++i) {
            guest.update(half);
            while (guest.poll(event)) leftAt = event.kind == Guest::Event::Kind::Leave ? i : leftAt;
        }
        CHECK(leftAt == updates);

        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.joined(); }));
        leftAt = 0;
        for (int i = 1; i <= 2 * updates && leftAt == 0; ++i) {
            ends.pollHost(half);
            leftAt = ends.count(Host::Event::Kind::Leave) > 0 ? i : 0;
        }
        CHECK(leftAt == updates);
    }
}

TEST("a guest challenged all along but never welcomed gives up TIMEOUT_SECONDS after it connected: no Challenge ends its silence") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest         guest;
    const Address at = connectChallenged(raw, guest, 0x1111);
    REQUIRE(at);

    // A Challenge echoing the token it holds before each frame of a fifth of a second, more than HELLO_SECONDS apart: each is answered at once.
    const float step = 0.2f;
    Guest::Event event;
    int leftAt = 0;
    for (int i = 1; i <= updatesPast(TIMEOUT_SECONDS, step) + 1 && leftAt == 0; ++i) {
        sendChallenge(raw, at, 0x1111, 0x1111);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        guest.update(step);
        while (guest.poll(event)) {
            if (event.kind == Guest::Event::Kind::Leave && event.ending == Ending::Silence) leftAt = i;
        }
    }
    CHECK(leftAt == updatesPast(TIMEOUT_SECONDS, step));
}

TEST("poll reads at most MAX_READS_PER_UPDATE datagrams between two updates, and the rest wait for the next") {
    Ends ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host = loopback(ends.host.localPort());
    ends.admitting = false;
    const Bytes proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));

    // Sent in batches a socket holds with room to spare, each read before the next: the bound and a batch more, in one update, the batch past it waiting in the socket.
    const size_t sent = MAX_READS_PER_UPDATE + 50;
    ends.host.update(FRAME);
    size_t joins = 0;
    Host::Event event;
    const auto read = [&](size_t expected) {
        for (int i = 0; i < ARRIVAL_MS && joins < expected; ++i) {
            while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
            if (joins < expected) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    for (size_t batch = 0; batch < sent; batch += 50) {
        const size_t count = std::min<size_t>(50, sent - batch);
        for (size_t i = 0; i < count; ++i) REQUIRE(raw.send(host, proven.data(), proven.size()));
        read(std::min(batch + count, MAX_READS_PER_UPDATE));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
    while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
    CHECK(joins == MAX_READS_PER_UPDATE);

    ends.host.update(FRAME);
    read(sent);
    CHECK(joins == sent);
}

TEST("a payload the guest refuses is not acknowledged, so its host hears it was not taken") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));

    // What the host's sends were numbered, and which the guest refuses.
    const auto takePayload = [&] {
        Guest::Event event;
        for (int i = 0; i < ARRIVAL_MS; ++i) {
            ends.guest.update(0.0f);
            while (ends.guest.poll(event)) {
                if (event.kind == Guest::Event::Kind::Payload) return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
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
    REQUIRE(ends.until([&] { return !ends.payloadsAtHost().empty(); }));
    const std::vector<uint16_t> acknowledged = acknowledgedIn(ends.atHost);
    CHECK(std::find(acknowledged.begin(), acknowledged.end(), taken) != acknowledged.end());
    CHECK(std::find(acknowledged.begin(), acknowledged.end(), refused) == acknowledged.end());

    // The guest's numbering, as its host acknowledges it.
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(ends.until([&] { return !ends.payloadsAtGuest().empty(); }));
    const std::vector<uint16_t> atGuest = acknowledgedIn(ends.atGuest);
    CHECK(std::find(atGuest.begin(), atGuest.end(), upSequence) != atGuest.end());
}

TEST("messages either way arrive once each and in order through loss, copies and reordering, a guest's said before its Welcome among them") {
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
        // What was held goes again later, out of order, each its own way.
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
    REQUIRE(ends.until([&] {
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
        return ends.messagesAtHost().size() == up.size() && ends.messagesAtGuest().size() == down.size();
    }, pump));
    CHECK(ends.messagesAtHost() == up);
    CHECK(ends.messagesAtGuest() == down);
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Message) CHECK(e.peer == ends.peer);
    }
}

TEST("a payload of MAX_PAYLOAD is a whole datagram, and a message waits for a packet with room for it") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    size_t largest = 0;
    relay.carry = [&](bool, Bytes& bytes) {
        largest = std::max(largest, bytes.size());
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    REQUIRE(ends.until([&] { return ends.joined(); }, pump));

    const Bytes most(MAX_PAYLOAD, 0x33);
    const Bytes message = {42};
    REQUIRE(ends.host.say(ends.peer, message.data(), message.size()));
    REQUIRE(ends.host.send(ends.peer, most.data(), most.size()));
    REQUIRE(ends.until([&] { return !ends.payloadsAtGuest().empty(); }, pump));
    CHECK(largest == UdpSocket::MAX_DATAGRAM);
    CHECK(ends.payloadsAtGuest().front() == most);
    CHECK(ends.messagesAtGuest().empty());

    const Bytes small = {1};
    REQUIRE(ends.host.send(ends.peer, small.data(), small.size()));
    REQUIRE(ends.until([&] { return !ends.messagesAtGuest().empty(); }, pump));
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{message});
}

TEST("messages ride a datagram as far as the room its payload leaves, to the byte, and the rest wait for the next") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));

    // Room for the messages' three bytes of header and two of the longest, each after its length: the third waits.
    const size_t longest = Vkm::Network::MAX_MESSAGE_BYTES;
    const Bytes  first(longest, 1);
    const Bytes  second(longest, 2);
    const Bytes  third(50, 3);
    const Bytes  payload(MAX_PAYLOAD + 1 - 3 - 2 * (1 + longest), 0x33);
    for (const Bytes& message : {first, second, third}) {
        REQUIRE(ends.host.say(ends.peer, message.data(), message.size()));
    }
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(ends.until([&] { return !ends.payloadsAtGuest().empty(); }));
    CHECK(ends.payloadsAtGuest().front() == payload);
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{first, second});

    REQUIRE(ends.host.send(ends.peer, nullptr, 0));
    REQUIRE(ends.until([&] { return ends.messagesAtGuest().size() == 3u; }));
    CHECK(ends.messagesAtGuest() == std::vector<Bytes>{first, second, third});
}

TEST("a datagram cut short, or whose messages do not decode, is taken no further, and the second is said once") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());
    REQUIRE(ends.until([&] { return ends.welcomed(); }, [&] { relay.pump(); }));

    // Cut to the header alone, then twice messages that say one follows with none there: the second time is not said.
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
        // Cut short, it never reaches the messages; the first whose messages do not decode is said. The clocks still, the guest sends nothing more.
        const auto pump = [&] { relay.pump(); };
        if (mangle == 1) REQUIRE(ends.until([] { return Vkm::Test::countInLog("did not decode") == 1; }, pump, 0.0f));
        ends.listen(pump);
        CHECK(Vkm::Test::countInLog("did not decode") == (mangle == 0 ? 0 : 1));
    }
    CHECK(ends.payloadsAtHost().empty());
    CHECK(ends.messagesAtHost().empty());

    relay.carry = [](bool, Bytes&) { return true; };
    REQUIRE(ends.until([&] {
        ends.guest.send(payload.data(), payload.size());
        return !ends.payloadsAtHost().empty();
    }, [&] { relay.pump(); }));
    CHECK(ends.payloadsAtHost().front() == payload);

    // Said once a conversation: the next one says it again.
    ends.connect(relay.address());
    REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Welcome) == 2u; }, [&] { relay.pump(); }));
    relay.carry = [&](bool up, Bytes& bytes) {
        if (!up || bytes[3] != DATA) return true;
        bytes.resize(23);
        bytes[22] = 0x01;
        return true;
    };
    ends.guest.send(payload.data(), payload.size());
    REQUIRE(ends.until([&] { return Vkm::Test::countInLog("did not decode") == 2; }, [&] { relay.pump(); }));
}

TEST("a connection's frames, once under way, allocate nothing: sends, polls and what they hand on, messages among it") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));

    // A message each way each frame, kept before the count: a message kept is an allocation of its own.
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
    // Until @p total have been handed on, with the clocks still, outside the count.
    const auto handedOn = [&](size_t total) {
        for (int i = 0; i < ARRIVAL_MS && messages < total; ++i) {
            ends.host.update(0.0f);
            while (ends.host.poll(atHost)) messages += atHost.kind == Host::Event::Kind::Message ? 1u : 0u;
            ends.guest.update(0.0f);
            while (ends.guest.poll(atGuest)) messages += atGuest.kind == Guest::Event::Kind::Message ? 1u : 0u;
            if (messages < total) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    for (int i = 0; i < 10; ++i) frame();
    handedOn(20);
    REQUIRE(messages == 20u);

    allocated = 0;
    messages  = 0;
    const size_t frames = 100;
    for (size_t i = 0; i < frames; ++i) frame();
    CHECK(allocated == 0u);
    handedOn(2 * frames);
    CHECK(messages == 2 * frames);
}

TEST("with the library's asserts on, a call outside its contract stops the program: a time not finite or below zero, a peer not the host's, any event but the Join the last poll handed on, bytes at null, a refusal with no payload, a time-out under TIMEOUT_SECONDS or not finite") {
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
    const auto sentAtNull = [](void (*send)(Ends&)) {
        return inChild([send] {
            Ends ends;
            ends.connect();
            REQUIRE(ends.until([&] { return ends.joined(); }));
            send(ends);
        });
    };
    CHECK(sentAtNull([](Ends& ends) { ends.host.send(ends.peer, nullptr, 2); }) == Ended::Stopped);
    CHECK(sentAtNull([](Ends& ends) { ends.guest.send(nullptr, 2); }) == Ended::Stopped);
    CHECK(inChild([] { Guest().refusePayload(); }) == Ended::Stopped);
    CHECK(inChild([] { Host().update(0.0f); }) == Ended::Returned);

    // A Join the last poll handed on, answered after a step: the next update, poll or close, or an answer already given.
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

    // An event the application made, naming another address.
    CHECK(answeredAfter(none, [](Ends& ends, const Host::Event& join) {
        Host::Event made = join;
        made.from = loopback(1);
        ends.host.refuse(made, nullptr, 0);
    }) == Ended::Stopped);

    // A payload refused after a send, which carried its acknowledgement out, after leaving, which closed what took it, or after a poll that handed on none.
    const auto refusedAfter = [](void (*step)(Ends&)) {
        return inChild([step] {
            Ends ends;
            ends.connect();
            REQUIRE(ends.until([&] { return ends.joined(); }));
            const Bytes one = {1};
            REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
            Guest::Event event;
            for (int i = 0; i < ARRIVAL_MS; ++i) {
                ends.guest.update(0.0f);
                while (ends.guest.poll(event)) {
                    if (event.kind != Guest::Event::Kind::Payload || event.bytes != one) continue;
                    step(ends);
                    ends.guest.refusePayload();
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    };
    CHECK(refusedAfter([](Ends& ends) { REQUIRE(ends.guest.send(nullptr, 0)); }) == Ended::Stopped);
    CHECK(refusedAfter([](Ends& ends) { ends.guest.leave(); }) == Ended::Stopped);
    CHECK(refusedAfter([](Ends& ends) {
        Guest::Event next;
        while (ends.guest.poll(next)) {}
    }) == Ended::Stopped);

    // A seated peer allowed less than TIMEOUT_SECONDS, which a live idle peer may stay silent for, or a time not finite.
    const auto allowed = [](float seconds) {
        return inChild([seconds] {
            Ends ends;
            ends.connect();
            REQUIRE(ends.until([&] { return ends.joined(); }));
            ends.host.setTimeout(ends.peer, seconds);
        });
    };
    const float under = std::nextafter(Vkm::Network::TIMEOUT_SECONDS, 0.0f);
    for (const float seconds : {0.0f, -1.0f, under, infinity, nan}) CHECK(allowed(seconds) == Ended::Stopped);
    CHECK(allowed(Vkm::Network::TIMEOUT_SECONDS) == Ended::Returned);
    CHECK(allowed(most) == Ended::Returned);
}

TEST("bytes past MAX_PAYLOAD are refused at either end, said once an opening, and nothing goes: the Join is left to answer, and a send refused for its size takes no number") {
    // One past, where a byte would go missing, and two past, where the room for messages would wrap.
    const Bytes onePast(MAX_PAYLOAD + 1, 7);
    const Bytes twoPast(MAX_PAYLOAD + 2, 7);
    Ends      ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Host::Event join = ends.joinOf(raw);
    CHECK(ends.host.admit(join, onePast.data(), onePast.size()) == NO_PEER);
    ends.host.refuse(join, onePast.data(), onePast.size());
    CHECK(Vkm::Test::countInLog("Refusing 1178 bytes to send") == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
    Bytes   bytes;
    Address from;
    CHECK(!raw.receive(bytes, from));
    // Each left the Join to answer.
    ends.host.refuse(join, SAID_NO.data(), SAID_NO.size());
    const Bytes refusal = receiveWithin(raw);
    REQUIRE(refusal.size() == 13u + SAID_NO.size());
    CHECK(refusal[3] == REFUSE);
    CHECK(Bytes(refusal.begin() + 13, refusal.end()) == SAID_NO);

    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));
    const uint16_t hostNext  = ends.host.nextSequence(ends.peer);
    const uint16_t guestNext = ends.guest.nextSequence();
    CHECK(!ends.host.send(ends.peer, onePast.data(), onePast.size()));
    CHECK(!ends.host.send(ends.peer, twoPast.data(), twoPast.size()));
    CHECK(!ends.guest.send(onePast.data(), onePast.size()));
    // Refused for its size, a send takes no number.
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

    // A guest's opening is its connect.
    ends.guest.leave();
    ends.connect();
    REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Welcome) == 2u; }));
    CHECK(!ends.guest.send(onePast.data(), onePast.size()));
    CHECK(Vkm::Test::countInLog("Refusing 1178 bytes to send") == 3);
}

TEST("a peer dropped with messages of its still to hand on has none handed on after it") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.welcomed(); }));

    const Bytes said    = {3};
    const Bytes payload = {4};
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.send(payload.data(), payload.size()));

    // Its payload handed on, its messages not yet: the application drops it there.
    Host::Event event;
    bool dropped = false;
    for (int i = 0; i < ARRIVAL_MS && !dropped; ++i) {
        ends.host.update(0.0f);
        while (!dropped && ends.host.poll(event)) {
            if (event.kind != Host::Event::Kind::Payload || event.bytes.empty()) continue;
            ends.host.drop(ends.peer);
            dropped = true;
        }
        if (!dropped) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(dropped);
    size_t after = 0;
    while (ends.host.poll(event)) ++after;
    CHECK(after == 0u);
}

TEST("a datagram forged from a peer's address with another token hands on none of the messages it carries") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    REQUIRE(ends.until([&] { return ends.welcomed(); }, pump));

    // Numbered as the guest's first message, which the inbox would take and the real first be skipped as its copy.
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
    REQUIRE(ends.until([&] {
        ends.guest.send(tick.data(), tick.size());
        return ends.messagesAtHost().size() >= said.size();
    }, pump));
    CHECK(ends.messagesAtHost() == said);
}

TEST("a datagram dropped unread counts against the read bound as one taken does, and opening again does not renew it") {
    Ends ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host = loopback(ends.host.localPort());
    ends.admitting = false;
    const Bytes hello  = datagram(HELLO, 1, helloBody(PROTOCOL));
    const Bytes proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));
    const Bytes junk   = {'n', 'o', 't', ' ', 'o', 'u', 'r', 's'};

    // Three quarters of the bound of no endpoint's, then Hellos to a batch past it, read batch by batch in one update: the Hellos the junk left room for are taken.
    const size_t junked = MAX_READS_PER_UPDATE * 3 / 4;
    const size_t total  = MAX_READS_PER_UPDATE + 50;
    const size_t room   = MAX_READS_PER_UPDATE - junked;
    ends.host.update(FRAME);
    size_t joins = 0;
    Host::Event event;
    const auto read = [&] {
        while (ends.host.poll(event)) joins += event.kind == Host::Event::Kind::Join ? 1u : 0u;
    };
    for (size_t batch = 0; batch < total; batch += 50) {
        for (size_t i = batch; i < std::min<size_t>(batch + 50, total); ++i) {
            const Bytes& sent = i < junked ? junk : proven;
            REQUIRE(raw.send(host, sent.data(), sent.size()));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
        read();
    }
    for (int i = 0; i < ARRIVAL_MS && joins < room; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        read();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
    read();
    CHECK(joins == room);

    REQUIRE(ends.host.open(0, PROTOCOL));
    REQUIRE(raw.send(loopback(ends.host.localPort()), hello.data(), hello.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
    while (ends.host.poll(event)) {}
    Bytes   bytes;
    Address from;
    CHECK(!raw.receive(bytes, from));
    ends.host.update(FRAME);
    while (ends.host.poll(event)) {}
    CHECK(receiveWithin(raw).size() == 20u);
}

TEST("a message riding a datagram the connection refuses as old is handed on, though its payload is not") {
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
    REQUIRE(ends.until([&] { return ends.joined(); }, pump));

    // The first goes with the message and is held back; the second, full, has no room for it, and arrives first.
    const Bytes said  = {8};
    const Bytes small = {1};
    const Bytes most(MAX_PAYLOAD, 2);
    holding = true;
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.send(small.data(), small.size()));
    REQUIRE(ends.until([&] { return !held.empty(); }, pump));
    REQUIRE(ends.guest.send(most.data(), most.size()));
    REQUIRE(ends.until([&] { return !ends.payloadsAtHost().empty(); }, pump));
    CHECK(ends.messagesAtHost().empty());

    // The clocks still, so no later packet, a keep-alive or another, carries the message.
    relay.back.send(relay.host, held.data(), held.size());
    REQUIRE(ends.until([&] { return !ends.messagesAtHost().empty(); }, pump, 0.0f));
    CHECK(ends.messagesAtHost() == std::vector<Bytes>{said});
    CHECK(ends.payloadsAtHost() == std::vector<Bytes>{most});
}

TEST("a seat's Welcome is said again only to a Hello carrying its token, only until its first packet comes, and the guest takes one") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    // Each Welcome kept from the guest, so its seat stays unanswered while the test speaks in its name.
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
    REQUIRE(ends.until([&] { return ends.peer != NO_PEER; }, pump));

    // Past KEEPALIVE_SECONDS, with the guest's Hellos held so no Welcome said again keeps the seat busy: neither a send nor a keep-alive goes before the Welcome arrived.
    holdHellos = true;
    const Bytes payload = {1};
    bool sent = false;
    for (int i = 0; i < updatesPast(KEEPALIVE_SECONDS, FRAME); ++i) {
        sent = ends.host.send(ends.peer, payload.data(), payload.size()) || sent;
        ends.frame(FRAME, pump);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(!sent);
    CHECK(dataDown == 0u);

    // From the seat's address, the relay no longer pumped, so what the host says to it comes to the test.
    Bytes   bytes;
    Address from;
    const auto flush = [&] {
        for (int i = 0; i < QUIET_MS; ++i) {
            ends.pollHost(0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            while (relay.back.receive(bytes, from)) {}
        }
    };
    // Waited for @p waitMs.
    const auto welcomeFor = [&](uint64_t carried, int waitMs) {
        const Bytes hello = datagram(HELLO, carried, helloBody(PROTOCOL));
        relay.back.send(relay.host, hello.data(), hello.size());
        for (int i = 0; i < waitMs; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ends.pollHost(0.0f);
            while (relay.back.receive(bytes, from)) {
                if (bytes[3] == WELCOME) return bytes;
            }
        }
        return Bytes{};
    };
    flush();
    CHECK(welcomeFor(token ^ 1u, QUIET_MS).empty());
    const Bytes again = welcomeFor(token, ARRIVAL_MS);
    REQUIRE(!again.empty());

    // The guest welcomed by it, and a Welcome said after that not taken as a second.
    REQUIRE(relay.front.send(relay.guest, again.data(), again.size()));
    REQUIRE(ends.until([&] { return ends.welcomed(); }));
    flush();
    const Bytes later = welcomeFor(token, ARRIVAL_MS);
    REQUIRE(!later.empty());
    REQUIRE(relay.front.send(relay.guest, later.data(), later.size()));
    for (int i = 0; i < QUIET_MS; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ends.pollGuest(0.0f);
    }
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);

    // Its first packet in, the seat is answered: sends go, no Hello draws a Welcome, and the guest says none.
    while (relay.front.receive(bytes, from)) {}
    hellosUp = 0;
    REQUIRE(ends.until([&] {
        ends.guest.send(payload.data(), payload.size());
        return !ends.payloadsAtHost().empty();
    }, pump));
    // As long as a Hello would wait, so one it still said would go.
    for (int i = 0; i < updatesPast(Guest::HELLO_SECONDS, FRAME); ++i) ends.frame(FRAME, pump);
    CHECK(ends.host.send(ends.peer, payload.data(), payload.size()));
    flush();
    CHECK(welcomeFor(token, QUIET_MS).empty());
    CHECK(hellosUp == 0u);
}

TEST("a Welcome, Data or Goodbye at another version of the wire is dropped unread at either end") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    uint8_t version = 2;
    relay.carry = [&](bool, Bytes& bytes) {
        if (bytes[3] == WELCOME || bytes[3] == DATA || bytes[3] == GOODBYE) bytes[2] = version;
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    REQUIRE(ends.until([&] { return ends.peer != NO_PEER; }, pump));
    ends.listen(pump);
    CHECK(!ends.welcomed());

    version = 1;
    const Bytes up   = {1};
    const Bytes down = {2};
    REQUIRE(ends.until([&] {
        ends.guest.send(up.data(), up.size());
        return !ends.payloadsAtHost().empty();
    }, pump));
    ends.listen(pump);
    ends.atHost.clear();
    ends.atGuest.clear();

    version = 2;
    for (int i = 0; i < 50; ++i) {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        ends.frame(FRAME, pump);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ends.guest.leave();
    ends.listen(pump);
    CHECK(ends.payloadsAtHost().empty());
    CHECK(ends.payloadsAtGuest().empty());
    CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
}

TEST("a host opened again draws a new key, and says again what it says once an opening") {
    Host host;
    REQUIRE(host.open(0, PROTOCOL));
    UdpSocket raw;
    REQUIRE(raw.open(0));
    size_t joins = 0;
    const Bytes onePast(MAX_PAYLOAD + 1, 7);
    const auto exchange = [&](const Bytes& sent) {
        raw.send(loopback(host.localPort()), sent.data(), sent.size());
        Bytes   answer;
        Bytes   bytes;
        Address from;
        Host::Event event;
        // Until the host answers or hands on a Join, then QUIET_MS more.
        const size_t before = joins;
        for (int i = 0, quiet = 0; i < ARRIVAL_MS && quiet < QUIET_MS; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            host.update(0.0f);
            while (host.poll(event)) {
                if (event.kind != Host::Event::Kind::Join) continue;
                ++joins;
                host.refuse(event, onePast.data(), onePast.size());
            }
            while (raw.receive(bytes, from)) answer = bytes;
            if (!answer.empty() || joins > before) ++quiet;
        }
        return answer;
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

TEST("a guest connects to no null address, sends nothing before its Welcome, and keeps no message while closed") {
    Guest guest;
    const Bytes one = {1};
    CHECK(!guest.connect(Address{}, PROTOCOL, nullptr, 0));
    CHECK(!guest.isOpen());
    CHECK(!guest.say(one.data(), one.size()));

    UdpSocket raw;
    REQUIRE(raw.open(0));
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    CHECK(!guest.send(one.data(), one.size()));
    guest.leave();
    CHECK(!guest.say(one.data(), one.size()));
}

TEST("a guest's poll reads at most MAX_READS_PER_UPDATE datagrams between two updates, a connect between them included, and the rest wait for the next") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest        guest;
    Guest::Event event;
    Address      at;
    // Connected, and heard from its new port: the token its Hello carries, past the goodbye from the port before.
    const auto connect = [&] {
        REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
        Bytes hello;
        do {
            hello = receiveWithin(raw, &at);
            REQUIRE(hello.size() >= 12u);
        } while (hello[3] != HELLO);
        return tokenOf(hello);
    };
    const auto spend = [&] { spendReads(raw, at, [&] { while (guest.poll(event)) {} }); };
    // Before the next update, waited for @p waitMs.
    const auto answersAtOnce = [&](uint64_t hello, uint64_t token, int waitMs) {
        sendChallenge(raw, at, hello, token);
        Bytes   bytes;
        Address from;
        for (int i = 0; i < waitMs; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            while (guest.poll(event)) {}
            if (raw.receive(bytes, from)) return tokenOf(bytes) == token;
        }
        return false;
    };

    // Updates of no time, so no Hello falls due: what the test hears is the answer to its Challenge alone.
    connect();
    guest.update(0.0f);
    spend();
    CHECK(!answersAtOnce(connect(), 0x5555, QUIET_MS));
    guest.update(0.0f);
    while (guest.poll(event)) {}
    const Bytes answer = receiveWithin(raw);
    REQUIRE(!answer.empty());
    CHECK(tokenOf(answer) == 0x5555u);

    // Spent again, then closed: an update while closed renews the bound as any does.
    spend();
    guest.leave();
    guest.update(0.0f);
    CHECK(answersAtOnce(connect(), 0x6666, ARRIVAL_MS));
}

TEST("a datagram that does not open with the tag, or a Hello, a Challenge or a Refuse shorter than its layout, is dropped unread") {
    Host host;
    REQUIRE(host.open(0, PROTOCOL));
    UdpSocket raw;
    REQUIRE(raw.open(0));
    // A whole Hello but for its first byte: a host that read it would challenge it.
    Bytes untagged = datagram(HELLO, 1, helloBody(PROTOCOL));
    untagged[0] = 'x';
    const Bytes shortHello = datagram(HELLO, 1);
    for (const Bytes& sent : {untagged, shortHello}) {
        REQUIRE(raw.send(loopback(host.localPort()), sent.data(), sent.size()));
    }
    Host::Event atHost;
    size_t handedOn = 0;
    for (int i = 0; i < QUIET_MS; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        host.update(0.0f);
        while (host.poll(atHost)) ++handedOn;
    }
    CHECK(handedOn == 0u);
    Bytes   bytes;
    Address from;
    CHECK(!raw.receive(bytes, from));

    Guest guest;
    REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
    Address     at;
    const Bytes hello = receiveWithin(raw, &at);
    REQUIRE(!hello.empty());
    // A Data before the Welcome, dropped, leaves an echo of the guest's token where a short datagram's own bytes would be read.
    Bytes echo(8);
    writeLittleEndian(&echo[0], tokenOf(hello));
    const Bytes stale          = datagram(DATA, 0, echo);
    const Bytes shortChallenge = datagram(CHALLENGE, 0x6666);
    const Bytes shortRefuse    = datagram(REFUSE, tokenOf(hello));
    // A whole Challenge echoing the token but for its first byte: a guest that read it would say Hello again.
    Bytes untaggedChallenge = datagram(CHALLENGE, 0x6666, echo);
    untaggedChallenge[0] = 'x';
    for (const Bytes& sent : {stale, shortChallenge, stale, shortRefuse, untaggedChallenge}) {
        REQUIRE(raw.send(at, sent.data(), sent.size()));
    }
    Guest::Event atGuest;
    for (int i = 0; i < QUIET_MS; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        guest.update(0.0f);
        while (guest.poll(atGuest)) ++handedOn;
    }
    CHECK(handedOn == 0u);
    CHECK(guest.isOpen());
    CHECK(!raw.receive(bytes, from));
}

TEST("a Goodbye carries no messages: the prefix, the header, the newest message taken and an empty flag") {
    Ends   ends;
    Relay  relay(ends.host.localPort());
    size_t goodbyeBytes = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up && bytes[3] == GOODBYE) goodbyeBytes = bytes.size();
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    REQUIRE(ends.until([&] { return ends.welcomed(); }, pump));
    const Bytes said = {3};
    REQUIRE(ends.guest.say(said.data(), said.size()));
    ends.guest.leave();
    REQUIRE(ends.until([&] { return ends.count(Host::Event::Kind::Leave) > 0; }, pump));
    CHECK(goodbyeBytes == 23u);
    CHECK(ends.messagesAtHost().empty());
}

TEST("an end closed while it hands on a payload hands on none of its datagram's messages after it") {
    const Bytes said    = {3};
    const Bytes payload = {4};
    {
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.welcomed(); }));
        REQUIRE(ends.guest.say(said.data(), said.size()));
        REQUIRE(ends.guest.send(payload.data(), payload.size()));
        Host::Event event;
        bool closed = false;
        for (int i = 0; i < ARRIVAL_MS && !closed; ++i) {
            ends.host.update(0.0f);
            while (!closed && ends.host.poll(event)) {
                if (event.kind != Host::Event::Kind::Payload || event.bytes != payload) continue;
                ends.host.close();
                closed = true;
            }
            if (!closed) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(closed);
        CHECK(!ends.host.poll(event));
    }
    {
        Ends ends;
        ends.connect();
        const Bytes tick = {0};
        REQUIRE(ends.until([&] {
            ends.guest.send(tick.data(), tick.size());
            return !ends.payloadsAtHost().empty();
        }));
        REQUIRE(ends.host.say(ends.peer, said.data(), said.size()));
        REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
        Guest::Event event;
        bool left = false;
        for (int i = 0; i < ARRIVAL_MS && !left; ++i) {
            ends.guest.update(0.0f);
            while (!left && ends.guest.poll(event)) {
                if (event.kind != Guest::Event::Kind::Payload || event.bytes != payload) continue;
                ends.guest.leave();
                left = true;
            }
            if (!left) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(left);
        CHECK(!ends.guest.poll(event));
    }
}

TEST("an end that sends each frame sends no keep-alive besides") {
    Ends ends;
    ends.connect();
    const Bytes up   = {1};
    const Bytes down = {2};
    REQUIRE(ends.until([&] {
        ends.guest.send(up.data(), up.size());
        return !ends.payloadsAtHost().empty();
    }));
    ends.atHost.clear();
    ends.atGuest.clear();
    for (int i = 0; i < updatesPast(KEEPALIVE_SECONDS, FRAME); ++i) {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        ends.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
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

TEST("a peer's time-out, the keep-alive and an unanswered Hello count only the seconds of update, not time that passes between its calls: the time-out falls due once the silence passes it, the others once their seconds are reached, at either end") {
    // A guest silent at its host and a host at its guest, two ends that sent once, and a guest whose Hello nothing answers.
    Ends silentGuest;
    silentGuest.connect();
    REQUIRE(silentGuest.until([&] { return silentGuest.joined(); }));
    Ends silentHost;
    silentHost.connect();
    REQUIRE(silentHost.until([&] { return silentHost.joined(); }));
    // Its frames went on after the Welcome until the host heard back: the guest's silence starts at a payload it takes with its clock still.
    const Bytes tick = {1};
    REQUIRE(silentHost.host.send(silentHost.peer, tick.data(), tick.size()));
    for (int i = 0; i < ARRIVAL_MS && silentHost.payloadsAtGuest().empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        silentHost.pollGuest(0.0f);
    }
    REQUIRE(!silentHost.payloadsAtGuest().empty());
    Ends quiet;
    quiet.connect();
    REQUIRE(quiet.until([&] { return quiet.joined(); }));
    REQUIRE(quiet.guest.send(tick.data(), tick.size()));
    REQUIRE(quiet.host.send(quiet.peer, tick.data(), tick.size()));
    const uint16_t guestNext = quiet.guest.nextSequence();
    const uint16_t hostNext  = quiet.host.nextSequence(quiet.peer);
    UdpSocket nobody;
    REQUIRE(nobody.open(0));
    Guest unanswered;
    REQUIRE(unanswered.connect(loopback(nobody.localPort()), PROTOCOL, nullptr, 0));
    REQUIRE(!receiveWithin(nobody).empty());

    // Each brought by its updates to its edge: the silence to TIMEOUT_SECONDS, which is not past it; the two ends and the Hello to the float under their seconds.
    const float silence        = Vkm::Network::MAX_SILENCE_PER_UPDATE;
    const int   silentUpdates  = static_cast<int>(Vkm::Network::TIMEOUT_SECONDS / silence);
    const float keepAliveShort = std::nextafter(Vkm::Network::KEEPALIVE_SECONDS, 0.0f);
    const float helloShort     = std::nextafter(Guest::HELLO_SECONDS, 0.0f);

    Guest::Event event;
    for (int i = 0; i < silentUpdates; ++i) {
        silentGuest.pollHost(silence);
        silentHost.pollGuest(silence);
    }
    quiet.frame(keepAliveShort);
    unanswered.update(helloShort);
    while (unanswered.poll(event)) {}

    // Wall time past the longest of their seconds, and updates by nothing: none falls due.
    std::this_thread::sleep_for(std::chrono::duration<float>(Vkm::Network::TIMEOUT_SECONDS + 0.5f));
    silentGuest.pollHost(0.0f);
    silentHost.pollGuest(0.0f);
    quiet.frame(0.0f);
    unanswered.update(0.0f);
    while (unanswered.poll(event)) {}
    std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
    CHECK(silentGuest.count(Host::Event::Kind::Leave) == 0u);
    CHECK(silentHost.count(Guest::Event::Kind::Leave) == 0u);
    CHECK(quiet.guest.nextSequence() == guestNext);
    CHECK(quiet.host.nextSequence(quiet.peer) == hostNext);
    Bytes   bytes;
    Address from;
    CHECK(!nobody.receive(bytes, from));

    // Then by update, epsilon more silence than the time-out, and the rest of the keep-alive's and the Hello's seconds (a float less its neighbor is exact): each falls due at once.
    const float past = std::numeric_limits<float>::epsilon();
    silentGuest.pollHost(past);
    CHECK(silentGuest.count(Host::Event::Kind::Leave) == 1u);
    silentHost.pollGuest(past);
    CHECK(silentHost.count(Guest::Event::Kind::Leave) == 1u);
    quiet.frame(Vkm::Network::KEEPALIVE_SECONDS - keepAliveShort);
    CHECK(quiet.guest.nextSequence() == static_cast<uint16_t>(guestNext + 1));
    CHECK(quiet.host.nextSequence(quiet.peer) == static_cast<uint16_t>(hostNext + 1));
    unanswered.update(Guest::HELLO_SECONDS - helloShort);
    while (unanswered.poll(event)) {}
    CHECK(!receiveWithin(nobody).empty());
}

TEST("a host and a guest that join, trade, keep each other alive and part leave no thread running between their calls: after each call of either, a join refused and one admitted, a payload refused, payloads and messages either way, a keep-alive each way, a drop, a leave and a close among them, the process runs no thread it did not before") {
#if defined(_WIN32)
    // Winsock and the system's random source load once a process, perhaps with threads of the system's: loaded here first, by calls not the library's, so their load is outside the span and the library's first socket and key inside it.
    WSADATA winsock;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
    closesocket(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    static_cast<void>(std::random_device{}());
#endif
    // The suite's hooks opened the log, which writes on a thread of its own, before the test began.
    const std::vector<uint64_t> before = threadIds();
    if (before.empty()) {
        Vkm::Test::skip("no /proc/self/task or Toolhelp snapshot lists the process's threads here");
    }
    size_t leftRunning = 0;  // Calls after which a thread runs that did not before.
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

        // A frame of both ends, each call counted: the host refuses the first Join and admits the next; the guest connects again once refused, and refuses the first payload that carries bytes.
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
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        const auto until = [&](const std::function<bool()>& done) {
            for (int i = 0; i < ARRIVAL_MS && !done(); ++i) frame(FRAME);
            return done();
        };
        REQUIRE(until([&] { return welcomed && answered; }));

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
        REQUIRE(until([&] { return refusedPayload && messagesAtHost > 0 && messagesAtGuest > 0; }));

        // A frame of KEEPALIVE_SECONDS with nothing sent: each end sends a keep-alive, which takes a number.
        const uint16_t hostNext = host.nextSequence(peer);
        counted();
        const uint16_t guestNext = guest.nextSequence();
        counted();
        frame(Vkm::Network::KEEPALIVE_SECONDS);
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

TEST("a guest that names its host by another of the host's addresses joins, talking to where the Challenge came from") {
    Ends ends;
    // A host bound to every address may answer 127.0.0.2 from 127.0.0.1, as Linux does.
    ends.connect(Address{0x7F000002u, ends.host.localPort()});
    REQUIRE(ends.until([&] { return ends.welcomed(); }));
    const Bytes up = {1};
    REQUIRE(ends.until([&] {
        ends.guest.send(up.data(), up.size());
        return !ends.payloadsAtHost().empty();
    }));

    // Where it talks, seen: named one socket and challenged from another, it says its next Hello to the other.
    UdpSocket named;
    UdpSocket answering;
    REQUIRE(named.open(0));
    REQUIRE(answering.open(0));
    Guest guest;
    REQUIRE(guest.connect(loopback(named.localPort()), PROTOCOL, nullptr, 0));
    Address     at;
    const Bytes hello = receiveWithin(named, &at);
    REQUIRE(hello.size() >= 12u);
    CHECK(answersChallenge(answering, guest, at, tokenOf(hello), 0x2222));
}

TEST("with the library's asserts off, a call outside its contract is refused: it changes nothing, answers false, NO_PEER or zero, and says why at Error") {
    if (Vkm::Log::ASSERTS) Vkm::Test::skip("the library's asserts are on in this build");
    // Whether the call said why, once, at Error.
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
    // Each in its call's name.
    const auto stranger = [](const std::string& call) {
        return call + "() names one of this host's peers, not 42";
    };
    CHECK(saysWhy(stranger("send").c_str(), [&] { CHECK(!host.send(42, one.data(), one.size())); }));
    CHECK(saysWhy(stranger("say").c_str(), [&] { CHECK(!host.say(42, one.data(), one.size())); }));
    CHECK(saysWhy(stranger("drop").c_str(), [&] { host.drop(42); }));
    CHECK(saysWhy(stranger("setTimeout").c_str(), [&] { host.setTimeout(42, 1.0f); }));
    CHECK(saysWhy(stranger("nextSequence").c_str(), [&] { CHECK(host.nextSequence(42) == 0u); }));
    CHECK(saysWhy(stranger("link").c_str(), [&] { CHECK(host.link(42).roundTrip == 0.0f); }));
    // A Join out of turn is refused as that before its bytes are weighed.
    for (const Bytes& bytes : {one, Bytes(MAX_PAYLOAD + 1, 7)}) {
        CHECK(saysWhy("a guest is admitted from the Join", [&] {
            CHECK(host.admit(Host::Event{}, bytes.data(), bytes.size()) == NO_PEER);
        }));
        CHECK(saysWhy("a guest is refused from the Join", [&] {
            host.refuse(Host::Event{}, bytes.data(), bytes.size());
        }));
    }
    CHECK(host.isOpen());
    CHECK(Vkm::Test::countInLog("A UDP send") == 0);

    Guest guest;
    CHECK(saysWhy("a guest refuses the payload", [&] { guest.refusePayload(); }));
    CHECK(guest.nextSequence() == 0u);
    CHECK(!guest.isOpen());

    // A Join answered after the next update, poll or close, or answered already: no seat, and nothing past what the first answer sent.
    const auto answeredAfter = [](const std::function<void(Ends&, const Host::Event&)>& step, size_t sent) {
        Ends      ends;
        UdpSocket raw;
        REQUIRE(raw.open(0));
        const Host::Event join = ends.joinOf(raw);
        step(ends, join);
        const PeerId seat = ends.host.admit(join, nullptr, 0);
        ends.host.refuse(join, nullptr, 0);
        return seat == NO_PEER && receivedOf(raw, sent) == sent;
    };
    CHECK(answeredAfter([](Ends& ends, const Host::Event&) { ends.host.update(0.0f); }, 0));
    // But not one by a time not finite or below zero, which does nothing.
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

    // An event the application made, naming another address: no seat, and nothing to the Join's address but the Welcome its own answer sends.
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
        const Bytes welcome = receiveWithin(raw);
        REQUIRE(welcome.size() >= 12u);
        CHECK(welcome[3] == WELCOME);
    }

    // A payload taken, then a poll that handed on none: refusing now takes nothing back.
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));
    const uint16_t taken = ends.host.nextSequence(ends.peer);
    REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
    REQUIRE(ends.until([&] { return !ends.payloadsAtGuest().empty(); }));
    ends.guest.refusePayload();
    REQUIRE(ends.guest.send(one.data(), one.size()));
    REQUIRE(ends.until([&] { return !ends.payloadsAtHost().empty(); }));
    const std::vector<uint16_t> acknowledged = acknowledgedIn(ends.atHost);
    CHECK(std::find(acknowledged.begin(), acknowledged.end(), taken) != acknowledged.end());

    // A time-out under TIMEOUT_SECONDS, or not finite, leaves the one the peer had: neither given up on sooner nor kept for ever.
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
    // Silent from the update its payload was taken at, the guest leaves at the update that passes the time-out kept.
    int leftAt = 0;
    for (int i = 1; i <= updatesPast(busy, 0.2f) + 2 && leftAt == 0; ++i) {
        ends.pollHost(0.2f);
        if (ends.count(Host::Event::Kind::Leave) > 0) leftAt = i;
    }
    CHECK(leftAt == updatesPast(busy, 0.2f));

    // An update by a time not finite, or below zero, does nothing: no silence, so each end gives up on the other, silent from then, at the update it would have.
    const auto updatesToLeave = [&](bool atHost) {
        Ends still;
        still.connect();
        REQUIRE(still.until([&] { return still.joined(); }));
        // Each end's silence starts at a payload it takes with its clock still.
        const Bytes tick = {1};
        REQUIRE(still.guest.send(tick.data(), tick.size()));
        REQUIRE(still.host.send(still.peer, tick.data(), tick.size()));
        REQUIRE(still.until([&] {
            return !still.payloadsAtHost().empty() && !still.payloadsAtGuest().empty();
        }, {}, 0.0f));
        for (const float time : {-1.0f, -infinity, infinity, nan}) {
            for (int i = 0; i < 40; ++i) still.frame(time);
        }
        const auto left = [&] {
            return still.count(Host::Event::Kind::Leave) + still.count(Guest::Event::Kind::Leave) > 0;
        };
        int updates = 0;
        while (updates <= updatesPast(TIMEOUT_SECONDS, MAX_SILENCE_PER_UPDATE) && !left()) {
            if (atHost) still.pollHost(Vkm::Network::MAX_SILENCE_PER_UPDATE);
            else        still.pollGuest(Vkm::Network::MAX_SILENCE_PER_UPDATE);
            ++updates;
        }
        return updates;
    };
    const int atHost  = updatesToLeave(true);
    const int atGuest = updatesToLeave(false);
    CHECK(atHost == updatesPast(TIMEOUT_SECONDS, MAX_SILENCE_PER_UPDATE));
    CHECK(atGuest == updatesPast(TIMEOUT_SECONDS, MAX_SILENCE_PER_UPDATE));

    // Nor the join token's: one given after them lapses two windows on, as ever.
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

    // Nor the host's read bound: the reads it spent stay spent, so a Hello waits for an update in range.
    {
        Ends          reading;
        Host::Event   event;
        const Address hostAt = loopback(reading.host.localPort());
        reading.host.update(0.0f);
        spendReads(raw, hostAt, [&] { while (reading.host.poll(event)) {} });
        reading.host.update(-1.0f);
        const Bytes hello = datagram(HELLO, 1, helloBody(PROTOCOL));
        REQUIRE(raw.send(hostAt, hello.data(), hello.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
        while (reading.host.poll(event)) {}
        Bytes   bytes;
        Address from;
        CHECK(!raw.receive(bytes, from));
        reading.host.update(0.0f);
        while (reading.host.poll(event)) {}
        CHECK(receiveWithin(raw).size() == 20u);
    }

    // Nor the guest's: a Challenge waits for an update in range.
    UdpSocket    peer;
    Guest        spent;
    Guest::Event event;
    Address      at;
    REQUIRE(peer.open(0));
    REQUIRE(spent.connect(loopback(peer.localPort()), PROTOCOL, nullptr, 0));
    const Bytes hello = receiveWithin(peer, &at);
    REQUIRE(hello.size() >= 12u);
    spendReads(peer, at, [&] { while (spent.poll(event)) {} });
    CHECK(saysWhy("a guest moves on by a finite time", [&] { spent.update(-1.0f); }));
    sendChallenge(peer, at, tokenOf(hello), 0x5555);
    std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
    while (spent.poll(event)) {}
    Bytes   bytes;
    Address from;
    CHECK(!peer.receive(bytes, from));
    spent.update(0.0f);
    while (spent.poll(event)) {}
    const Bytes answer = receiveWithin(peer);
    REQUIRE(answer.size() >= 12u);
    CHECK(tokenOf(answer) == 0x5555u);

    // Nor its Hello's: one unanswered is said again HELLO_SECONDS on, as ever.
    UdpSocket    hearing;
    Guest        saying;
    Guest::Event said;
    REQUIRE(hearing.open(0));
    REQUIRE(saying.connect(loopback(hearing.localPort()), PROTOCOL, nullptr, 0));
    REQUIRE(receiveWithin(hearing).size() >= 12u);
    for (const float time : {-1.0f, -infinity, infinity, nan}) saying.update(time);
    saying.update(Guest::HELLO_SECONDS);
    while (saying.poll(said)) {}
    CHECK(receiveWithin(hearing).size() >= 12u);
}

TEST("a host keeps its guests apart: what each says is handed on as its own, what is sent one reaches it alone, and the second leaves alone, by silence and by goodbye") {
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
    REQUIRE(ends.until([&] { return ends.joined(); }, [&] { relay.pump(); }));
    const PeerId first = ends.peer;

    // The second straight to the host, polled between the host and the first.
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
    REQUIRE(ends.until([&] { return ends.peer != first && heard(ends.peer); }, between));
    const PeerId other = ends.peer;

    const Bytes one = {1};
    const Bytes two = {2};
    REQUIRE(ends.guest.say(one.data(), one.size()));
    REQUIRE(second.say(two.data(), two.size()));
    REQUIRE(ends.guest.send(one.data(), one.size()));
    REQUIRE(second.send(two.data(), two.size()));
    REQUIRE(ends.until([&] {
        return ends.payloadsAtHost().size() == 2u && ends.messagesAtHost().size() == 2u;
    }, between));
    for (const auto& e : ends.atHost) {
        if (e.bytes == one) CHECK(e.peer == first);
        if (e.bytes == two) CHECK(e.peer == other);
    }

    const Bytes three = {3};
    const Bytes four  = {4};
    REQUIRE(ends.host.send(first, three.data(), three.size()));
    REQUIRE(ends.host.say(other, four.data(), four.size()));
    REQUIRE(ends.host.send(other, four.data(), four.size()));
    REQUIRE(ends.until([&] {
        return !ends.payloadsAtGuest().empty() && !bytesOf(atSecond, Guest::Event::Kind::Message).empty();
    }, between));
    CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{three});
    CHECK(ends.messagesAtGuest().empty());
    CHECK(bytesOf(atSecond, Guest::Event::Kind::Payload) == std::vector<Bytes>{four});
    CHECK(bytesOf(atSecond, Guest::Event::Kind::Message) == std::vector<Bytes>{four});

    // A datagram of the first's, old when it comes, read just after one of the second's: its message is still the first's.
    const Bytes late = {5};
    const Bytes most(MAX_PAYLOAD, 6);
    holding = true;
    REQUIRE(ends.guest.say(late.data(), late.size()));
    REQUIRE(ends.guest.send(one.data(), one.size()));
    REQUIRE(ends.until([&] { return !held.empty(); }, between));
    REQUIRE(ends.guest.send(most.data(), most.size()));
    REQUIRE(ends.until([&] { return ends.payloadsAtHost().back() == most; }, between));
    REQUIRE(second.send(two.data(), two.size()));
    REQUIRE(relay.back.send(relay.host, held.data(), held.size()));
    REQUIRE(ends.until([&] { return ends.messagesAtHost().size() == 3u; }, between));
    for (const auto& e : ends.atHost) {
        if (e.bytes == late) CHECK(e.peer == first);
    }

    // The second silent past its time-out while the first goes on: the Leave is the second's.
    polling = false;
    ends.atHost.clear();
    for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) {
        ends.frame(0.2f, between);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(ends.count(Host::Event::Kind::Leave) == 1u);
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Leave) CHECK(e.peer == other);
    }

    // The second back, a new peer, then gone by goodbye: the first goes on.
    polling = true;
    REQUIRE(second.connect(loopback(ends.host.localPort()), PROTOCOL, nullptr, 0));
    const auto seatedAgain = [&] { return ends.peer != first && ends.peer != other && heard(ends.peer); };
    REQUIRE(ends.until(seatedAgain, between));
    const PeerId third = ends.peer;
    second.leave();
    ends.atHost.clear();
    const Bytes seven = {7};
    REQUIRE(ends.until([&] {
        ends.guest.send(seven.data(), seven.size());
        return ends.count(Host::Event::Kind::Leave) == 1u && !ends.payloadsAtHost().empty();
    }, between));
    for (const auto& e : ends.atHost) {
        if (e.kind == Host::Event::Kind::Leave) CHECK(e.peer == third);
        if (e.kind == Host::Event::Kind::Payload) CHECK(e.peer == first);
    }
}

TEST("each end's link times the round trip and counts the packets it lost") {
    Ends   ends;
    Relay  relay(ends.host.localPort());
    // Every fourth Data each way lost. Of the connection's packets each way, those carried are what the receiver takes, and those lost before one carried what it counts as missed.
    struct Way {
        size_t data    = 0;
        size_t carried = 0;
        size_t lost    = 0;  ///< Since the last carried.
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
    REQUIRE(ends.until([&] { return ends.joined(); }, pump));

    const Bytes tick = {1};
    for (int i = 0; i < 100; ++i) {
        ends.guest.send(tick.data(), tick.size());
        ends.host.send(ends.peer, tick.data(), tick.size());
        ends.frame(FRAME, pump);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ends.listen(pump);
    for (const Vkm::Network::Link& link : {ends.host.link(ends.peer), ends.guest.link()}) {
        CHECK(link.roundTrip > 0.0f);
        CHECK(link.roundTrip > link.roundTripVariation);
    }
    const auto lossOf = [](const Way& way) {
        return static_cast<float>(way.missed) / static_cast<float>(way.carried + way.missed);
    };
    CHECK(upward.missed > 0u);
    CHECK(ends.host.link(ends.peer).lossFraction == lossOf(upward));
    CHECK(ends.guest.link().lossFraction == lossOf(downward));
}

TEST("a link reads zero until a trip is timed, then the round trip, and how much it varies once trips differ") {
    Ends ends;
    // Not connected, the guest has no connection to time.
    const Vkm::Network::Link none = ends.guest.link();
    CHECK(none.roundTrip == 0.0f);
    CHECK(none.roundTripVariation == 0.0f);
    CHECK(none.lossFraction == 0.0f);
    ends.connect();
    REQUIRE(ends.until([&] { return ends.welcomed(); }));
    // The Welcome acknowledges nothing, and the host has yet to hear the guest's answer to it.
    for (const Vkm::Network::Link& link : {ends.host.link(ends.peer), ends.guest.link()}) {
        CHECK(link.roundTrip == 0.0f);
        CHECK(link.roundTripVariation == 0.0f);
    }
    REQUIRE(ends.until([&] { return ends.joined(); }));

    // The guest's trip is the update between its send and the poll that hears the host's answer.
    const Bytes tick = {1};
    const auto trip = [&](float seconds) {
        const size_t atHost  = ends.payloadsAtHost().size();
        const size_t atGuest = ends.payloadsAtGuest().size();
        REQUIRE(ends.guest.send(tick.data(), tick.size()));
        ends.guest.update(seconds);
        for (int i = 0; i < ARRIVAL_MS && ends.payloadsAtHost().size() == atHost; ++i) {
            ends.pollHost(0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ends.host.send(ends.peer, tick.data(), tick.size()));
        for (int i = 0; i < ARRIVAL_MS && ends.payloadsAtGuest().size() == atGuest; ++i) {
            ends.pollGuest(0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ends.payloadsAtGuest().size() > atGuest);
    };
    trip(0.1f);
    CHECK_NEAR(ends.guest.link().roundTrip, 0.1f, 1e-6f);
    CHECK(ends.guest.link().roundTripVariation == 0.0f);
    trip(0.3f);
    CHECK_NEAR(ends.guest.link().roundTrip, 0.12f, 1e-6f);
    CHECK_NEAR(ends.guest.link().roundTripVariation, 0.02f, 1e-6f);
}

TEST("a datagram waiting in the socket is heard before its sender is given up on, at either end") {
    // Each end alone polled to its last update under the time-out; the update that takes it past finds the packet first.
    {
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.joined(); }));
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        const Bytes up = {1};
        REQUIRE(ends.guest.send(up.data(), up.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
        ends.pollHost(Vkm::Network::MAX_SILENCE_PER_UPDATE);
        CHECK(ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(ends.payloadsAtHost() == std::vector<Bytes>{up});
    }
    {
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.joined(); }));
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollGuest(0.2f);
        const Bytes down = {2};
        REQUIRE(ends.host.send(ends.peer, down.data(), down.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
        ends.pollGuest(Vkm::Network::MAX_SILENCE_PER_UPDATE);
        CHECK(ends.count(Guest::Event::Kind::Leave) == 0u);
        CHECK(ends.payloadsAtGuest() == std::vector<Bytes>{down});
    }
}

TEST("an end destroyed says goodbye: a guest to its host, a host to its guest") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    {
        Guest guest;
        REQUIRE(guest.connect(loopback(raw.localPort()), PROTOCOL, nullptr, 0));
        REQUIRE(!receiveWithin(raw).empty());
    }
    const Bytes fromGuest = receiveWithin(raw);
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
    const Bytes fromHost = receiveWithin(raw);
    REQUIRE(fromHost.size() >= 12u);
    CHECK(fromHost[3] == GOODBYE);
}

TEST("an end opened or connected again first says goodbye to what it had, and a host opened again names no peer it named before") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));
    const PeerId first = ends.peer;

    ends.connect();
    REQUIRE(ends.until([&] {
        return ends.count(Host::Event::Kind::Leave) > 0 && ends.count(Guest::Event::Kind::Welcome) == 2u;
    }));
    for (const auto& e : ends.atHost) {
        if (e.kind != Host::Event::Kind::Leave) continue;
        CHECK(e.peer == first);
        CHECK(e.ending == Ending::Goodbye);
    }
    const PeerId second = ends.peer;
    CHECK(second != first);

    REQUIRE(ends.host.open(0, PROTOCOL));
    REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Leave) > 0; }));
    CHECK(ends.atGuest.back().ending == Ending::Goodbye);

    ends.connect();
    REQUIRE(ends.until([&] { return ends.count(Guest::Event::Kind::Welcome) == 3u; }));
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
        const std::vector<Guest::Event> events = eventsOf(guest, 1);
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
    const std::vector<Guest::Event> welcomed = eventsOf(guest, 1);
    REQUIRE(welcomed.size() == 1u);
    CHECK(welcomed.front().kind == Guest::Event::Kind::Welcome);
    CHECK(welcomed.front().bytes == SAID_WELCOME);

    // Each in the host's name and carrying what the guest holds: a welcomed guest takes neither.
    const Bytes refuse = datagram(REFUSE, seat, {static_cast<uint8_t>(Refusal::Host)});
    sendChallenge(raw, at, seat, 0x8888);
    REQUIRE(raw.send(at, refuse.data(), refuse.size()));
    CHECK(eventsOf(guest).empty());
    CHECK(guest.isOpen());
    Bytes   bytes;
    Address from;
    bool helloAgain = false;
    while (raw.receive(bytes, from)) helloAgain = helloAgain || bytes[3] == HELLO;
    CHECK(!helloAgain);
}

TEST("a Hello said twice is one Join: once its guest is seated, the second draws the Welcome again") {
    Ends ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address host   = loopback(ends.host.localPort());
    const Bytes   proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));
    REQUIRE(raw.send(host, proven.data(), proven.size()));
    REQUIRE(raw.send(host, proven.data(), proven.size()));

    std::vector<uint8_t> kinds;
    Bytes   bytes;
    Address from;
    for (int i = 0; i < ARRIVAL_MS && kinds.size() < 2u; ++i) {
        ends.pollHost(0.0f);
        while (raw.receive(bytes, from)) kinds.push_back(bytes[3]);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(kinds == (std::vector<uint8_t>{WELCOME, WELCOME}));
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
}

TEST("a host past its first windows of ten seconds takes a guest whose token proves by the window before, and seats it under that token, and challenges one two windows old again") {
    Ends      ends;
    UdpSocket raw;
    REQUIRE(raw.open(0));
    ends.host.update(25.0f);
    const uint64_t token = ends.tokenFor(raw);
    ends.host.update(10.0f);
    const Host::Event join = ends.joinOf(raw, token);
    REQUIRE(ends.host.admit(join, nullptr, 0) != NO_PEER);
    const Bytes welcome = receiveWithin(raw);
    REQUIRE(welcome.size() >= 12u);
    CHECK(welcome[3] == WELCOME);
    CHECK(tokenOf(welcome) == token);

    // Two windows on, a token proves nothing: a Challenge again, no Join.
    UdpSocket late;
    REQUIRE(late.open(0));
    const uint64_t old = ends.tokenFor(late);
    ends.host.update(static_cast<float>(2 * JoinCookie::WINDOW_SECONDS));
    const Bytes stale = datagram(HELLO, old, helloBody(PROTOCOL));
    REQUIRE(late.send(loopback(ends.host.localPort()), stale.data(), stale.size()));
    const Bytes again = ends.answer(late);
    REQUIRE(again.size() == 20u);
    CHECK(again[3] == CHALLENGE);
    CHECK(tokenOf(again) != old);
}

TEST("a message is handed on after the payload of the datagram that brought it, at either end") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));

    // Said, then sent: the send's datagram is the first to carry the message.
    const Bytes said    = {3};
    const Bytes payload = {4};
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    REQUIRE(ends.host.say(ends.peer, said.data(), said.size()));
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(ends.until([&] { return !ends.messagesAtHost().empty() && !ends.messagesAtGuest().empty(); }));

    const auto messageFollows = [&](const auto& events) {
        const auto carrier = std::find_if(events.begin(), events.end(), [&](const auto& e) {
            return e.bytes == payload;
        });
        return carrier != events.end() && carrier + 1 != events.end() && (carrier + 1)->bytes == said;
    };
    CHECK(messageFollows(ends.atHost));
    CHECK(messageFollows(ends.atGuest));
}

TEST("a poll fills the whole event: a field its kind does not use, and every field once nothing comes, reads as a new event's, at either end") {
    using HostKind  = Host::Event::Kind;
    using GuestKind = Guest::Event::Kind;
    Ends ends;

    // One event each, kept across every poll as a caller keeps it; a copy after each poll, with what it answered.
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
    const auto until = [&](const std::function<bool()>& done) {
        for (int i = 0; i < ARRIVAL_MS && !done(); ++i) {
            pollHost(FRAME);
            pollGuest(FRAME);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    };

    // Refused for its protocol, then joined: a Join, a payload and a Welcome after a Refused.
    ends.connect(loopback(ends.host.localPort()), PROTOCOL + 1);
    REQUIRE(until([&] { return guestSaw(GuestKind::Refused) == 1; }));
    ends.connect();
    REQUIRE(until([&] { return guestSaw(GuestKind::Welcome) == 1 && hostSaw(HostKind::Payload) == 1; }));

    // A payload and a message each way: a message after an acknowledging payload.
    const Bytes said    = {9};
    const Bytes payload = {8};
    REQUIRE(ends.host.say(ends.peer, said.data(), said.size()));
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(ends.guest.say(said.data(), said.size()));
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    REQUIRE(until([&] { return guestSaw(GuestKind::Message) == 1 && hostSaw(HostKind::Message) == 1; }));

    // Each end polled alone past the time-out, then joined again: a Join and a Welcome after a Leave for silence.
    const float step = Vkm::Network::MAX_SILENCE_PER_UPDATE;
    for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, step) && guestSaw(GuestKind::Leave) == 0; ++i) pollGuest(step);
    // The first takes the keep-alives the guest sent while it was polled alone.
    for (int i = 0; i <= updatesPast(TIMEOUT_SECONDS, step) && hostSaw(HostKind::Leave) == 0; ++i) pollHost(step);
    REQUIRE(guestSaw(GuestKind::Leave) == 1);
    REQUIRE(hostSaw(HostKind::Leave) == 1);
    ends.connect();
    REQUIRE(until([&] { return guestSaw(GuestKind::Welcome) == 2 && hostSaw(HostKind::Join) == 2; }));

    // A payload the leaving end took, then its Goodbye, at either end: a Leave after a Payload, its Goodbye acknowledging that payload.
    const auto took = [&](const auto& polls, auto kind) {
        return std::count_if(polls.begin(), polls.end(), [&](const auto& p) {
            return p.second && p.first.kind == kind && p.first.bytes == payload;
        });
    };
    REQUIRE(until([&] { return ends.host.nextSequence(ends.peer) != 0; }));
    REQUIRE(ends.host.send(ends.peer, payload.data(), payload.size()));
    REQUIRE(until([&] { return took(atGuest, GuestKind::Payload) == 2; }));
    ends.guest.leave();
    REQUIRE(until([&] { return hostSaw(HostKind::Leave) == 2; }));
    ends.connect();
    REQUIRE(until([&] {
        return guestSaw(GuestKind::Welcome) == 3 && ends.host.nextSequence(ends.peer) != 0;
    }));
    REQUIRE(ends.guest.send(payload.data(), payload.size()));
    REQUIRE(until([&] { return took(atHost, HostKind::Payload) == 2; }));
    ends.host.drop(ends.peer);
    REQUIRE(until([&] { return guestSaw(GuestKind::Leave) == 2; }));

    // A Welcome after the Welcome, which only a host outside the protocol sends, acknowledging the guest's answer: a poll that hands on nothing after it.
    UdpSocket raw;
    REQUIRE(raw.open(0));
    const Address at = connectChallenged(raw, ends.guest, 0x7777);
    REQUIRE(at);
    const Bytes welcome = datagram(WELCOME, 0x7777, connectedBody(2));
    REQUIRE(raw.send(at, welcome.data(), welcome.size()));
    Bytes   reply;
    Address from;
    for (int i = 0; i < ARRIVAL_MS && !raw.receive(reply, from); ++i) {
        pollGuest(0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(reply.size() >= 14u);
    REQUIRE(reply[3] == DATA);
    Bytes again = datagram(WELCOME, 0x7777, connectedBody(3));
    writeLittleEndian(&again[14], readLittleEndian<uint16_t>(&reply[12]));
    REQUIRE(raw.send(at, again.data(), again.size()));
    // The first datagram to acknowledge the answer: a trip timed shows it taken.
    for (int i = 0; i < ARRIVAL_MS && ends.guest.link().roundTrip <= 0.0f; ++i) {
        pollGuest(FRAME);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(ends.guest.link().roundTrip > 0.0f);
    REQUIRE(guestSaw(GuestKind::Welcome) == 4);

    const auto asNew = [](const auto& polled) { return unusedAsNew(polled.first, polled.second); };
    CHECK(std::all_of(atHost.begin(), atHost.end(), asNew));
    CHECK(std::all_of(atGuest.begin(), atGuest.end(), asNew));
}

TEST("once an update's reads are spent, an end still sweeps: a host gives up a silent guest, and a guest sends its keep-alive") {
    // Each datagram read hands on an event, so no poll finds the socket empty before the bound is spent: in batches a socket holds, each read before the next.
    const auto spend = [](const std::function<void()>& send, const std::function<bool()>& take) {
        for (size_t read = 0; read < MAX_READS_PER_UPDATE; read += 32) {
            const size_t batch = std::min<size_t>(32, MAX_READS_PER_UPDATE - read);
            for (size_t i = 0; i < batch; ++i) send();
            std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
            for (size_t i = 0; i < batch; ++i) REQUIRE(take());
        }
    };
    {
        // Its guest silent past the time-out, the host reads a Join per proven Hello.
        Ends      ends;
        UdpSocket raw;
        REQUIRE(raw.open(0));
        ends.connect();
        REQUIRE(ends.until([&] { return ends.joined(); }));
        const Bytes proven = datagram(HELLO, ends.tokenFor(raw), helloBody(PROTOCOL));
        for (int i = 1; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) ends.pollHost(0.2f);
        ends.host.update(Vkm::Network::MAX_SILENCE_PER_UPDATE);
        Host::Event event;
        spend(
            [&] { REQUIRE(raw.send(loopback(ends.host.localPort()), proven.data(), proven.size())); },
            [&] { return ends.host.poll(event) && event.kind == Host::Event::Kind::Join; }
        );
        REQUIRE(ends.host.poll(event));
        CHECK(event.kind == Host::Event::Kind::Leave);
        CHECK(event.ending == Ending::Silence);
    }
    {
        // The guest, quiet for KEEPALIVE_SECONDS, reads a Payload per datagram its host sends.
        Ends ends;
        ends.connect();
        REQUIRE(ends.until([&] { return ends.joined(); }));
        ends.atHost.clear();
        ends.guest.update(Vkm::Network::KEEPALIVE_SECONDS);
        Guest::Event event;
        spend(
            [&] { REQUIRE(ends.host.send(ends.peer, nullptr, 0)); },
            [&] { return ends.guest.poll(event) && event.kind == Guest::Event::Kind::Payload; }
        );
        CHECK(!ends.guest.poll(event));
        for (int i = 0; i < ARRIVAL_MS && ends.atHost.empty(); ++i) {
            ends.pollHost(0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ends.atHost.size() == 1u);
        CHECK(ends.atHost.front().kind == Host::Event::Kind::Payload);
        CHECK(ends.atHost.front().bytes.empty());
    }
}

TEST("a Hello or a Refuse carrying more than MAX_PAYLOAD bytes is dropped unread, and one carrying MAX_PAYLOAD is taken") {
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
            const size_t before = joins.size();
            for (int i = 0; i < (size == MAX_PAYLOAD ? ARRIVAL_MS : QUIET_MS) && joins.size() == before; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                ends.host.update(0.0f);
                while (ends.host.poll(event)) {
                    if (event.kind == Host::Event::Kind::Join) joins.push_back(event.bytes.size());
                }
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
        const Bytes hello = receiveWithin(raw, &at);
        REQUIRE(hello.size() >= 12u);
        std::vector<size_t> refused;
        for (const size_t size : {MAX_PAYLOAD + 1, MAX_PAYLOAD}) {
            Bytes reason(1 + size, 7);
            reason[0] = static_cast<uint8_t>(Refusal::Host);
            const Bytes refuse = datagram(REFUSE, tokenOf(hello), reason);
            REQUIRE(raw.send(at, refuse.data(), refuse.size()));
            for (const auto& e : eventsOf(guest, size == MAX_PAYLOAD ? 1u : 0u)) {
                if (e.kind == Guest::Event::Kind::Refused) refused.push_back(e.bytes.size());
            }
        }
        CHECK(refused == std::vector<size_t>{MAX_PAYLOAD});
    }
}

TEST("an end whose socket will not open answers false and stays closed: a host on a port another socket holds, a guest with no descriptor to spare") {
    UdpSocket holder;
    REQUIRE(holder.open(0));
    Host host;
    CHECK(!host.open(holder.localPort(), PROTOCOL));
    CHECK(!host.isOpen());
    CHECK(host.localPort() == 0u);
#if defined(_WIN32)
    Vkm::Test::skip("a guest's socket is kept from opening by the descriptor limit, which Windows has not");
#else
    // The lowest free descriptor made the limit: the guest's socket would be past it.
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

TEST("either end's say refuses an empty message, one past MAX_MESSAGE_BYTES, and one past MESSAGE_WINDOW waiting") {
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));
    const Bytes one = {1};
    const Bytes tooLong(Vkm::Network::MAX_MESSAGE_BYTES + 1, 7);
    CHECK(!ends.guest.say(one.data(), 0));
    CHECK(!ends.host.say(ends.peer, one.data(), 0));
    CHECK(!ends.guest.say(tooLong.data(), tooLong.size()));
    CHECK(!ends.host.say(ends.peer, tooLong.data(), tooLong.size()));
    for (size_t i = 0; i < Vkm::Network::MESSAGE_WINDOW; ++i) {
        REQUIRE(ends.guest.say(one.data(), one.size()));
        REQUIRE(ends.host.say(ends.peer, one.data(), one.size()));
    }
    CHECK(!ends.guest.say(one.data(), one.size()));
    CHECK(!ends.host.say(ends.peer, one.data(), one.size()));
}

TEST("an end drops the kinds only the other end sends, and a host what comes from where no seat is, each carrying the seat's token and numbered far ahead") {
    Ends     ends;
    Relay    relay(ends.host.localPort());
    uint64_t seat = 0;
    relay.carry = [&](bool up, Bytes& bytes) {
        if (up && bytes.size() >= 12u && bytes[3] == DATA) seat = tokenOf(bytes);
        return true;
    };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    REQUIRE(ends.until([&] { return ends.joined() && seat != 0; }, pump));

    // Numbered 30000, carrying a payload of 9: an end that took one would hand it on, and refuse every real datagram after it.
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
    REQUIRE(ends.until([&] {
        ends.guest.send(up.data(), up.size());
        ends.host.send(ends.peer, down.data(), down.size());
        return ends.payloadsAtHost().size() >= atHost + 3 && ends.payloadsAtGuest().size() >= atGuest + 3;
    }, pump));
    const Bytes nine = {9};
    for (const Bytes& payload : ends.payloadsAtHost()) CHECK(payload != nine);
    for (const Bytes& payload : ends.payloadsAtGuest()) CHECK(payload != nine);
    // Nor is any handed on as an event of another kind.
    CHECK(ends.count(Host::Event::Kind::Join) == 1u);
    CHECK(ends.count(Guest::Event::Kind::Welcome) == 1u);
}

TEST("a guest that leaves before its Welcome arrived is gone at the host at once") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    relay.carry = [](bool up, Bytes& bytes) { return up || bytes.size() < 4u || bytes[3] != WELCOME; };
    ends.connect(relay.address());
    const auto pump = [&] { relay.pump(); };
    REQUIRE(ends.until([&] { return ends.peer != NO_PEER; }, pump));
    ends.guest.leave();
    REQUIRE(ends.until([&] { return ends.count(Host::Event::Kind::Leave) > 0; }, pump));
    CHECK(ends.atHost.back().peer == ends.peer);
    CHECK(ends.atHost.back().ending == Ending::Goodbye);
}

TEST("a guest challenged again while it joins takes the newer token and address and says Hello with them at its next Hello, at once only to the first Challenge in HELLO_SECONDS, as from a host opened again, and to a new connect's first") {
    UdpSocket raw;
    REQUIRE(raw.open(0));
    Guest guest;
    const Address at = connectChallenged(raw, guest, 0x1111);
    REQUIRE(at);

    // Another, its clock still, and a third nine tenths of HELLO_SECONDS on, from another address: neither is answered at once.
    UdpSocket other;
    REQUIRE(other.open(0));
    sendChallenge(other, at, 0x1111, 0x2222);
    eventsOf(guest);
    guest.update(Guest::HELLO_SECONDS * 0.9f);
    sendChallenge(other, at, 0x2222, 0x2323);
    eventsOf(guest);
    Bytes   bytes;
    Address from;
    CHECK(!other.receive(bytes, from));
    CHECK(!raw.receive(bytes, from));

    // The next Hello, once HELLO_SECONDS have passed since the last, carries the newest token to where it came from.
    guest.update(Guest::HELLO_SECONDS);
    Guest::Event event;
    while (guest.poll(event)) {}
    const Bytes next = receiveWithin(other);
    REQUIRE(next.size() >= 12u);
    CHECK(next[3] == HELLO);
    CHECK(tokenOf(next) == 0x2323u);

    // Past HELLO_SECONDS after the one it answered at once, another is answered at once.
    CHECK(answersChallenge(other, guest, at, 0x2323, 0x3333));

    // A connect starts over: its first Challenge is answered at once.
    CHECK(connectChallenged(raw, guest, 0x4444));
}

TEST("an acknowledgement never names a number nextSequence gave a send that was refused: a host's to a seat whose Welcome is said again, a guest's before its Welcome") {
    Ends  ends;
    Relay relay(ends.host.localPort());
    // The first Welcomes kept from the guest, so its Hellos come again and each draws the Welcome again.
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
    REQUIRE(ends.until([&] {
        return ends.payloadsAtHost().size() >= 3u && ends.payloadsAtGuest().size() >= 3u;
    }, sendEach));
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

TEST("a message riding a datagram not taken, with another behind it in the socket, is handed on once, at either end") {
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
        REQUIRE(ends.until([&] { return ends.joined(); }, pump));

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

        // The first carries the message and is held back; the second, full, has no room for it, and is taken first.
        const Bytes said  = {8};
        const Bytes small = {1};
        const Bytes most(MAX_PAYLOAD, 2);
        holding = true;
        REQUIRE(say(said));
        REQUIRE(send(small));
        REQUIRE(ends.until([&] { return !held.empty(); }, pump));
        REQUIRE(send(most));
        REQUIRE(ends.until([&] { return !payloads().empty(); }, pump));
        REQUIRE(messages().empty());

        // The old one, then the next, carrying the message again, both waiting before the receiver reads either: the inbox took it from the first.
        if (up) REQUIRE(relay.back.send(relay.host, held.data(), held.size()));
        else REQUIRE(relay.front.send(relay.guest, held.data(), held.size()));
        REQUIRE(send(small));
        std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
        relay.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(QUIET_MS));
        for (int i = 0, quiet = 0; i < ARRIVAL_MS && quiet < QUIET_MS; ++i) {
            if (up) ends.pollHost(0.0f);
            else ends.pollGuest(0.0f);
            if (!messages().empty()) ++quiet;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(messages() == std::vector<Bytes>{said});
    }
}

TEST("a host keeps every guest alive while no application sends, says goodbye to every guest as it closes, and hands on one guest's messages after another is dropped") {
    // Ends' guest and a second, each joined and heard from.
    struct Two {
        Ends                      ends;
        Guest                     second;
        std::vector<Guest::Event> atSecond;
        PeerId                    first = NO_PEER;
        PeerId                    other = NO_PEER;

        Two() {
            ends.connect();
            REQUIRE(ends.until([&] { return ends.joined(); }));
            first = ends.peer;
            REQUIRE(second.connect(loopback(ends.host.localPort()), PROTOCOL, nullptr, 0));
            const auto heardFromSecond = [&] {
                const auto fromSecond = [&](const Host::Event& e) {
                    return e.kind == Host::Event::Kind::Payload && e.peer == ends.peer;
                };
                return ends.peer != first && std::any_of(ends.atHost.begin(), ends.atHost.end(), fromSecond);
            };
            REQUIRE(ends.until(heardFromSecond, [&] { pollSecond(FRAME); }));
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
    {
        Two two;
        // Past the time-out, a fifth of a second a frame: only keep-alives hold either way.
        for (int i = 0; i < updatesPast(TIMEOUT_SECONDS, 0.2f); ++i) {
            two.frame(0.2f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(two.ends.count(Host::Event::Kind::Leave) == 0u);
        CHECK(two.ends.count(Guest::Event::Kind::Leave) == 0u);
        CHECK(two.leavesAtSecond() == 0u);

        two.ends.host.close();
        REQUIRE(two.ends.until([&] {
            return two.ends.count(Guest::Event::Kind::Leave) > 0 && two.leavesAtSecond() > 0;
        }, [&] { two.pollSecond(FRAME); }));
        CHECK(two.ends.atGuest.back().ending == Ending::Goodbye);
        CHECK(two.atSecond.back().ending == Ending::Goodbye);
    }
    {
        Two two;
        const std::vector<Bytes> said = {{1}, {2}};
        const Bytes payload = {3};
        for (const Bytes& message : said) REQUIRE(two.ends.guest.say(message.data(), message.size()));
        REQUIRE(two.ends.guest.send(payload.data(), payload.size()));

        // The first's payload handed on, its messages not yet: the application drops the second there.
        bool dropped = false;
        std::vector<Bytes> messages;
        Host::Event event;
        for (int i = 0; i < ARRIVAL_MS && messages.size() < said.size(); ++i) {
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
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(dropped);
        CHECK(messages == said);
    }
}

TEST("an update by the largest finite time is taken as any other: the ends stay joined, a link stays finite, and a token two windows old proves nothing") {
    const float most = std::numeric_limits<float>::max();
    Ends ends;
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));
    // Twice before a poll at each end, so the time since a packet went passes what a float holds.
    ends.host.update(most);
    ends.guest.update(most);
    ends.frame(most);
    const Bytes one = {1};
    REQUIRE(ends.host.send(ends.peer, one.data(), one.size()));
    REQUIRE(ends.guest.send(one.data(), one.size()));
    const auto took = [&](const std::vector<Bytes>& payloads) {
        return std::count(payloads.begin(), payloads.end(), one) > 0;
    };
    REQUIRE(ends.until([&] { return took(ends.payloadsAtHost()) && took(ends.payloadsAtGuest()); }));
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

TEST("endpoints.cpp's own checks tell an infinity from a number under a consumer's -ffast-math too") {
    // Read at run time, as the checks read a link's round trip. Under -ffinite-math-only, which -ffast-math holds, the check answers the other way.
    volatile float infinity = std::numeric_limits<float>::infinity();
    CHECK(!std::isfinite(infinity));
}

TEST("an end's send answers false when its socket would not send it, which the socket says") {
#if defined(_WIN32)
    Vkm::Test::skip("the test puts a file under a socket's descriptor, which a Windows socket has not");
#else
    const int hostAt = lowestFreeDescriptor();
    Ends      ends;
    const int guestAt = lowestFreeDescriptor();
    ends.connect();
    REQUIRE(ends.until([&] { return ends.joined(); }));

    // Descriptors that name no socket: a send fails.
    const Bytes one = {1};
    REQUIRE(::dup2(STDERR_FILENO, hostAt) == hostAt);
    CHECK(!ends.host.send(ends.peer, one.data(), one.size()));
    REQUIRE(::dup2(STDERR_FILENO, guestAt) == guestAt);
    CHECK(!ends.guest.send(one.data(), one.size()));
    CHECK(Vkm::Test::countInLog("A UDP send to") == 2);
#endif
}
