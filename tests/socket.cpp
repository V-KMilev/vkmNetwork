// UdpSocket over the loopback, and Address as text.

#include <cstdint>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#if !defined(_WIN32)
    #include <arpa/inet.h>
    #include <netinet/in.h>
    #include <signal.h>
    #include <spawn.h>
    #include <sys/resource.h>
    #include <sys/socket.h>
    #include <sys/wait.h>
    #include <unistd.h>

    #include "descriptor.h"

extern char** environ;
#endif

#include "vkm_log/assert.h"
#include "vkm_log/log_file.h"

#include "vkm_network/address.h"
#include "vkm_network/detail/winsock_api.h"
#include "vkm_network/udp_socket.h"

#include "vkm_test/check.h"
#include "vkm_test/scratch.h"

namespace {

using Vkm::Network::Address;
using Vkm::Network::UdpSocket;

Address loopback(const UdpSocket& socket) { return Address{0x7F000001u, socket.localPort()}; }

std::vector<uint8_t> bytesOf(const std::string& text) { return {text.begin(), text.end()}; }

void sendRaw(const Address& to, const std::vector<uint8_t>& bytes) {
    // A plain socket, unlike a UdpSocket, sends datagrams of any size.
    REQUIRE(Vkm::Network::ensureWinsock());
    sockaddr_in target{};
    target.sin_family      = AF_INET;
    target.sin_addr.s_addr = htonl(to.ipv4);
    target.sin_port        = htons(to.port);
    const auto* address = reinterpret_cast<const sockaddr*>(&target);
    const auto* data    = reinterpret_cast<const char*>(bytes.data());
#if defined(_WIN32)
    const SOCKET handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(handle != INVALID_SOCKET);
    const auto sent = ::sendto(handle, data, static_cast<int>(bytes.size()), 0, address, sizeof(target));
    ::closesocket(handle);
#else
    const int handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(handle >= 0);
    const auto sent = ::sendto(handle, data, bytes.size(), 0, address, sizeof(target));
    ::close(handle);
#endif
    REQUIRE(sent >= 0);
    REQUIRE(static_cast<size_t>(sent) == bytes.size());
}

} // namespace

TEST("two sockets on the loopback can send to each other") {
    UdpSocket a;
    UdpSocket b;
    REQUIRE(a.open(0));
    REQUIRE(b.open(0));
    CHECK(a.isOpen());
    CHECK(a.localPort() != 0);
    CHECK(a.localPort() != b.localPort());

    const std::vector<uint8_t> ping = bytesOf("ping");
    CHECK(a.send(loopback(b), ping.data(), ping.size()));
    std::vector<uint8_t> got;
    Address              from;
    WAIT_FOR(b.receive(got, from));
    CHECK(got == ping);
    CHECK(from == loopback(a));

    const std::vector<uint8_t> pong = bytesOf("pong!");
    CHECK(b.send(from, pong.data(), pong.size()));
    WAIT_FOR(a.receive(got, from));
    CHECK(got == pong);
    CHECK(from == loopback(b));

    // Having nothing to read is not a failure, and is not logged.
    CHECK(!a.receive(got, from));
    CHECK(got.empty());
    CHECK(Vkm::Test::logText().find("WARNING") == std::string::npos);
}

TEST("an empty datagram is sent and read like any other") {
    UdpSocket socket;
    REQUIRE(socket.open(0));
    const std::vector<uint8_t> after = bytesOf("after");
    CHECK(socket.send(loopback(socket), nullptr, 0));
    CHECK(socket.send(loopback(socket), after.data(), after.size()));

    std::vector<uint8_t> got = bytesOf("stale");
    Address              from;
    WAIT_FOR(socket.receive(got, from));
    CHECK(got.empty());
    CHECK(from.ipv4 == 0x7F000001u);
    WAIT_FOR(socket.receive(got, from));
    CHECK(got == after);
}

TEST("a datagram past MAX_DATAGRAM is refused when sent and dropped when it arrives") {
    UdpSocket a;
    UdpSocket b;
    REQUIRE(a.open(0));
    REQUIRE(b.open(0));

    const std::vector<uint8_t> big(UdpSocket::MAX_DATAGRAM + 1, 0xAB);
    const std::vector<uint8_t> most(UdpSocket::MAX_DATAGRAM, 0xCD);
    CHECK(!a.send(loopback(b), big.data(), big.size()));
    CHECK(!a.send(loopback(b), big.data(), big.size()));
    CHECK(Vkm::Test::countInLog("Refusing a") == 1);
    CHECK(a.send(loopback(b), most.data(), most.size()));
    std::vector<uint8_t> got;
    Address              from;
    WAIT_FOR(b.receive(got, from));
    CHECK(got == most);

    sendRaw(loopback(b), big);
    sendRaw(loopback(b), std::vector<uint8_t>(1500, 0xEF));
    sendRaw(loopback(b), bytesOf("small"));
    // A dropped datagram still says where it came from.
    from = {};
    WAIT_FOR(b.receive(got, from));
    CHECK(got.empty());
    CHECK(from.ipv4 == 0x7F000001u);
    CHECK(Vkm::Test::countInLog("Dropping a datagram larger") == 1);
    from = {};
    WAIT_FOR(b.receive(got, from));
    CHECK(got.empty());
    CHECK(from.ipv4 == 0x7F000001u);
    WAIT_FOR(b.receive(got, from));
    CHECK(got == bytesOf("small"));
    CHECK(Vkm::Test::countInLog("Dropping a datagram larger") == 1);
}

TEST("a socket holds as many full datagrams as it is opened for, or logs that the system does not") {
    // More than Linux holds for a socket that asks for nothing.
    constexpr size_t BACKLOG = 150;
    UdpSocket socket;
    UdpSocket sender;
    REQUIRE(socket.open(0, BACKLOG));
    REQUIRE(sender.open(0));
    const std::vector<uint8_t> full(UdpSocket::MAX_DATAGRAM, 0xCD);
    for (size_t i = 0; i < BACKLOG; ++i) REQUIRE(sender.send(loopback(socket), full.data(), full.size()));
    // The loopback keeps the order, so all of them have landed once a later datagram is there.
    REQUIRE(sender.send(loopback(sender), nullptr, 0));
    std::vector<uint8_t> got;
    Address              from;
    WAIT_FOR(sender.receive(got, from));
    size_t held = 0;
    while (socket.receive(got, from)) ++held;
    const int said = Vkm::Test::countInLog("The system holds");
    CHECK((held == BACKLOG || said == 1));
}

TEST("the first socket that the system holds less for logs it, and no other socket") {
#if defined(_WIN32)
    Vkm::Test::skip("the test reads the system's limit from /proc, which Windows has not");
#else
    size_t limit = 0;
    if (!(std::ifstream("/proc/sys/net/core/rmem_max") >> limit)) Vkm::Test::skip("the system does not tell its limit");
    UdpSocket within;
    REQUIRE(within.open(0, limit / UdpSocket::MAX_DATAGRAM));
    CHECK(Vkm::Test::countInLog("The system holds") == 0);
    // Too many for the system to count in, so it asks for as many as an int holds.
    UdpSocket most;
    REQUIRE(most.open(0, std::numeric_limits<size_t>::max()));
    const size_t asked = std::numeric_limits<int>::max() / UdpSocket::MAX_DATAGRAM * UdpSocket::MAX_DATAGRAM;
    CHECK(Vkm::Test::countInLog("The system holds " + std::to_string(limit) + " bytes") == 1);
    CHECK(Vkm::Test::countInLog("not the " + std::to_string(asked) + " asked for") == 1);
    UdpSocket past;
    REQUIRE(past.open(0, limit / UdpSocket::MAX_DATAGRAM + 1));
    CHECK(Vkm::Test::countInLog("The system holds") == 1);
#endif
}

TEST("a failed send is logged once until a send succeeds") {
    UdpSocket socket;
    REQUIRE(socket.open(0));
    // The broadcast address, which a socket may not send to before it asks to broadcast.
    const Address broadcast{0xFFFFFFFFu, 9};
    const uint8_t byte = 0x42;
    CHECK(!socket.send(broadcast, &byte, 1));
    CHECK(!socket.send(broadcast, &byte, 1));
    CHECK(Vkm::Test::countInLog("A UDP send to") == 1);
    // The line gives the system's reason.
    CHECK(Vkm::Test::countInLog("only part of it went") == 0);

    CHECK(socket.send(loopback(socket), &byte, 1));
    CHECK(!socket.send(broadcast, &byte, 1));
    CHECK(Vkm::Test::countInLog("A UDP send to") == 2);
}

TEST("a failed read is logged once until a read succeeds, and told from a socket read empty") {
#if defined(_WIN32)
    Vkm::Test::skip("the test puts a file under the socket's descriptor, which a Windows socket has not");
#else
    const int descriptor = lowestFreeDescriptor();
    UdpSocket socket;
    UdpSocket sender;
    REQUIRE(socket.open(0));
    REQUIRE(sender.open(0));
    const int kept = ::dup(descriptor);
    REQUIRE(kept >= 0);

    // The descriptor now names no socket, so each read fails.
    REQUIRE(::dup2(STDERR_FILENO, descriptor) == descriptor);
    std::vector<uint8_t> bytes;
    Address              from;
    CHECK(!socket.receive(bytes, from));
    CHECK(!socket.receive(bytes, from));
    CHECK(socket.lastReadFailed());
    CHECK(Vkm::Test::countInLog("A UDP read failed") == 1);

    // The descriptor names the socket again, so a read succeeds.
    REQUIRE(::dup2(kept, descriptor) == descriptor);
    ::close(kept);
    const uint8_t byte = 0x42;
    REQUIRE(sender.send(loopback(socket), &byte, 1));
    WAIT_FOR(socket.receive(bytes, from));
    CHECK(!socket.lastReadFailed());
    CHECK(!socket.receive(bytes, from));
    CHECK(!socket.lastReadFailed());
    REQUIRE(::dup2(STDERR_FILENO, descriptor) == descriptor);
    CHECK(!socket.receive(bytes, from));
    CHECK(Vkm::Test::countInLog("A UDP read failed") == 2);
#endif
}

TEST("a socket that is opened again or destroyed frees its port") {
    UdpSocket socket;
    REQUIRE(socket.open(0));
    const uint16_t port = socket.localPort();
    REQUIRE(socket.open(port));
    CHECK(socket.localPort() == port);

    uint16_t freed = 0;
    {
        UdpSocket destroyed;
        REQUIRE(destroyed.open(0));
        freed = destroyed.localPort();
    }
    UdpSocket again;
    CHECK(again.open(freed));
}

TEST("a socket that cannot open leaves no descriptor open") {
#if defined(_WIN32)
    Vkm::Test::skip("the test sets the descriptor limit by setrlimit, which Windows has not");
#else
    UdpSocket held;
    REQUIRE(held.open(0));
    // A failed bind gives its descriptor back.
    const int lowest = lowestFreeDescriptor();
    UdpSocket refused;
    CHECK(!refused.open(held.localPort()));
    CHECK(lowestFreeDescriptor() == lowest);

    // No descriptor is to spare.
    rlimit before{};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &before) == 0);
    rlimit none = before;
    none.rlim_cur = static_cast<rlim_t>(lowest);
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &none) == 0);
    UdpSocket  socket;
    const bool opened = socket.open(0);
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &before) == 0);
    CHECK(!opened);
    CHECK(Vkm::Test::countInLog("Could not create a UDP socket") == 1);
#endif
}

TEST("a socket that is opened again logs a datagram that is too large once more") {
    UdpSocket socket;
    REQUIRE(socket.open(0));
    const std::vector<uint8_t> big(UdpSocket::MAX_DATAGRAM + 1, 0xAB);
    CHECK(!socket.send(loopback(socket), big.data(), big.size()));
    socket.close();
    REQUIRE(socket.open(0));
    CHECK(!socket.send(loopback(socket), big.data(), big.size()));
    CHECK(!socket.send(loopback(socket), big.data(), big.size()));
    CHECK(Vkm::Test::countInLog("Refusing a") == 2);
}

TEST("a socket can be closed twice or before it was opened, and a closed one reads nothing") {
    UdpSocket never;
    never.close();
    never.close();
    CHECK(!never.isOpen());

    UdpSocket socket;
    REQUIRE(socket.open(0));
    socket.close();
    socket.close();
    CHECK(!socket.isOpen());
    CHECK(socket.localPort() == 0);

    std::vector<uint8_t> got = bytesOf("stale");
    Address              from;
    CHECK(!socket.receive(got, from));
    CHECK(got.empty());
    CHECK(!never.receive(got, from));
    // A closed socket has nothing to read, which is not a failed read.
    CHECK(Vkm::Test::countInLog("A UDP read failed") == 0);
}

TEST("with asserts on, a send from a closed socket, from null or to no address stops the program") {
    if (!Vkm::Log::ASSERTS) Vkm::Test::skip("the library's asserts are off in this build");
    using Vkm::Test::Ended;
    using Vkm::Test::inChild;

    const uint8_t byte = 0x42;
    const Address somewhere{0x7F000001u, 9};
    const auto sendsTo = [&](const Address& to, const uint8_t* bytes) {
        return inChild([&] {
            UdpSocket socket;
            REQUIRE(socket.open(0));
            socket.send(to, bytes, 1);
        });
    };
    CHECK(inChild([&] { UdpSocket().send(somewhere, &byte, 1); }) == Ended::Stopped);
    CHECK(sendsTo(Address{0, 9}, &byte) == Ended::Stopped);
    CHECK(sendsTo(Address{0x7F000001u, 0}, &byte) == Ended::Stopped);
    CHECK(sendsTo(somewhere, nullptr) == Ended::Stopped);
    CHECK(sendsTo(somewhere, &byte) == Ended::Returned);
}

TEST("opening a port in use fails and logs why, with the library's name and the NET category") {
    UdpSocket first;
    REQUIRE(first.open(0));
    UdpSocket second;
    CHECK(!second.open(first.localPort()));
    CHECK(!second.isOpen());

    const std::string said = "Could not bind port " + std::to_string(first.localPort()) + ": ";
    bool found = false;
    std::istringstream log(Vkm::Test::logText());
    for (std::string text; std::getline(log, text);) {
        const auto line = Vkm::Log::parseLine(text);
        if (!line || line->message.find(said) == std::string_view::npos) continue;
        found = true;
        CHECK(line->message.size() > said.size());
        CHECK(line->suffix == "VKM-NETWORK");
        CHECK(line->category == "NET");
        CHECK(line->level == Vkm::Log::Level::Error);
    }
    CHECK(found);
}

TEST("resolve() reads host:port or a host with a fallback port, and looks up names") {
    const Address full = Address::resolve("127.0.0.1:27015");
    CHECK(full.ipv4 == 0x7F000001u);
    CHECK(full.port == 27015);
    CHECK(full.toString() == "127.0.0.1:27015");
    CHECK(full == (Address{0x7F000001u, 27015}));
    CHECK(full != (Address{0x7F000001u, 27016}));
    CHECK(full != (Address{0x7F000002u, 27015}));

    const Address bare = Address::resolve("10.1.2.3", 4000);
    CHECK(bare.ipv4 == 0x0A010203u);
    CHECK(bare.port == 4000);

    const Address addresses[] = {{0xC0A80001u, 1}, {0xFFFFFFFEu, 65535}, {0x01020304u, 80}};
    for (const Address& address : addresses) {
        CHECK(Address::resolve(address.toString()) == address);
    }

    CHECK(Address::resolve("localhost:27015") == (Address{0x7F000001u, 27015}));
}

TEST("resolve() and parsePort() refuse text that is no address or port and log nothing") {
    const char* const junk[] = {
        "", ":27015", "127.0.0.1:", "127.0.0.1:abc", "127.0.0.1:27015x", "127.0.0.1:0",
        "127.0.0.1:65536", "127.0.0.1:99999999999", "127.0.0.1:-1",
    };
    for (const char* text : junk) CHECK(!Address::resolve(text, 27015));
    CHECK(!Address::resolve("127.0.0.1"));
    CHECK(Vkm::Test::countInLog("VKM-NETWORK") == 0);

    uint16_t port = 7;
    CHECK(Address::parsePort("65535", port));
    CHECK(port == 65535);
    CHECK(Address::parsePort("9010", port));
    CHECK(port == 9010);
    CHECK(!Address::parsePort("65536", port));
    CHECK(!Address::parsePort("", port));
    CHECK(!Address::parsePort("0", port));
    CHECK(!Address::parsePort(" 80", port));
    CHECK(port == 9010);
}

TEST("a socket is not passed on to the programs that the process starts") {
#if defined(_WIN32)
    Vkm::Test::skip("the test starts a program by posix_spawn, which Windows has not");
#else
    UdpSocket socket;
    REQUIRE(socket.open(0));
    const uint16_t port = socket.localPort();
    char program[] = "sleep";
    char seconds[] = "10";
    char* arguments[] = {program, seconds, nullptr};
    pid_t child = 0;
    REQUIRE(posix_spawnp(&child, program, nullptr, nullptr, arguments, environ) == 0);
    socket.close();
    UdpSocket again;
    CHECK(again.open(port));
    kill(child, SIGKILL);
    int status = 0;
    waitpid(child, &status, 0);
#endif
}
