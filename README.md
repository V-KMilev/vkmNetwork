# vkmNetwork

vkmNetwork connects the players of a game over a network. One program opens a `Host`, and the others join it with a `Guest`. The library does the joining, and then carries bytes between them over UDP, the same way on Windows and Linux.

It has four parts, which are headers under `vkm_network/`:

| Part                                              | What it gives a program                                                                            |
|---------------------------------------------------|----------------------------------------------------------------------------------------------------|
| [`host.h` and `guest.h`](#the-host-and-the-guest) | The two ends of a connection: joining, payloads, messages, the round trip, and knowing who is gone |
| [`udp_socket.h` and `address.h`](#the-socket)     | A UDP socket that never makes a frame wait, and an IPv4 address                                    |
| [`bit_stream.h`](#the-bit-stream)                 | Writing numbers into a packet with exactly the bits they need, and reading them back               |
| [`quantize.h`](#the-coders)                       | Turning a float or a rotation into a few bits, with the same result on every machine               |

Most games use only the two ends and write their payloads with the bit stream. The library does not know what the bytes mean.

```
the game's state --> BitWriter --> Host::send ==== UDP ====> Guest::poll --> BitReader --> the game's state
```

## A first program

Each end works the same way once a frame: `update` with the seconds that passed, then `poll` until it returns false, then the sends.

```cpp
using namespace Vkm::Network;

// The host.
Host host;
if (!host.open(port, PROTOCOL)) return;  // port 0 lets the system pick one
Host::Event event;                       // kept across frames, so its buffers are reused

host.update(frameSeconds);
while (host.poll(event)) {
    switch (event.kind) {
        case Host::Event::Kind::Join:     // answer it before the next poll, update or close
            if (wanted) peer = host.admit(event, welcome.data(), welcome.size());
            else        host.refuse(event, why.data(), why.size());
            break;
        case Host::Event::Kind::Payload: read(event.bytes); break;
        case Host::Event::Kind::Message: read(event.bytes); break;  // each one once, in order
        case Host::Event::Kind::Leave:   peer = NO_PEER; break;     // event.ending says how
    }
}
if (peer != NO_PEER) host.send(peer, payload.data(), payload.size());

// The guest. It updates and polls in the same way.
Guest guest;
const Address to = Address::resolve("127.0.0.1:27750");
if (!to) return;  // the text names no address
if (!guest.connect(to, PROTOCOL, hello.data(), hello.size())) return;
if (!guest.say(choice.data(), choice.size())) return;  // a message: it waits for the Welcome and arrives once
```

## The parts

The headers document every call, and [how it works](docs/how-it-works.md) explains what happens behind them.

### The host and the guest

A `Host` listens on a port and has any number of peers. A `Guest` joins one host. Each owns its socket and does everything a connection needs.

**Joining.** A guest says Hello, with the number of the application's protocol and bytes for the application to check. The host first makes the guest prove that it receives what is sent to its address. Then it hands the application a `Join` event, and the application answers with `admit` or `refuse`. The guest gets a `Welcome` or a `Refused` event.

**There are two ways to send:**

- **`send` sends a payload once.** It may be lost, and then it is not sent again. Use it for what changes every frame, and always put the current state in the next payload.
- **`say` sends a message that arrives once, in order.** The library keeps a message, and puts it in every packet with room for it until the other end confirms it. Use it for what must not be lost, such as a choice a player made. At most 32767 messages can wait.

**Knowing what arrived.** Each `Payload` event lists the sends of your own that the other end has confirmed, by the numbers that `nextSequence` gave. `link` tells the round trip, and how many of the other end's packets were taken and missed since the connection began; the loss over a span is the missed share of what both counts grew by in it.

**How much may wait.** `Host::open` and `Guest::connect` take a [backlog](docs/how-it-works.md#the-backlog): how many datagrams the system keeps, and how many are read, between two updates. A host's default is for 32 peers, and a guest's for its one host. Linux may hold fewer until `net.core.rmem_max` is raised, and then the log says so once.

**Leaving.** A peer leaves when it says goodbye, or when it has been silent for longer than its time-out: `TIMEOUT_SECONDS`, or more where `Host::setTimeout` allows it. An end with nothing to send sends an empty payload now and then, so a quiet peer is not taken for a lost one.

More: [the endpoints](docs/how-it-works.md#the-endpoints), [the connection](docs/how-it-works.md#the-connection), [messages](docs/how-it-works.md#messages-once-in-order).

### The socket

`UdpSocket` sends and receives datagrams and never waits for one. `Address` is an IPv4 host and a port, which `Address::resolve` reads from text such as "127.0.0.1:27750". Each end makes its own socket, so most games need only the address to join.

A datagram is at most `UdpSocket::MAX_DATAGRAM` bytes, which is 1200, and a payload at most `MAX_PAYLOAD` of them. Anything longer is refused, not split.

More: [the socket](docs/how-it-works.md#the-socket).

### The bit stream

`BitWriter` packs each value into exactly as many bits as you give it, and `BitReader` reads the values back in the same order. A read past the end gives zero and marks the reader as failed, so a damaged packet can be read safely. A reader can begin at any bit, so one part of a packet can be read again by itself.

### The coders

The coders write a float in fewer bits than its own 32. `toSigned` codes a value around zero, such as a velocity, and zero always comes back as exactly zero. `toFixed` codes a value on an even grid, such as a position, and `fixedBits` says how many bits the grid needs. `writeRotation` codes a rotation as the three smallest components of its quaternion.

More: [the bit stream and the coders](docs/how-it-works.md#the-bit-stream-and-the-coders).

## Rules that hold everywhere

- **Two builds can always refuse each other with a reason.** A guest that speaks another protocol, or another version of the wire, is refused in datagrams that every version reads.
- **The token is not encryption.** The token on every datagram after the join proves that the sender hears what is sent to its address. It hides nothing and signs nothing.
- **The wire is the same on every machine.** Numbers are little-endian, and the coders give the same bits everywhere. This holds when the library is built by its own CMake and without link-time optimization; [how it works](docs/how-it-works.md#the-same-bits-on-every-machine) says what can break it.
- **Only `update` moves the clock.** A time-out, a keep-alive and a repeated Hello count the seconds that `update` is given, and not the time between its calls. No thread of the library runs between its calls.
- **One thread at a time uses an object.** The library locks nothing, and does not notice when two threads use one `Host`. Two objects may be on two threads.
- **A call that a header rules out is the caller's error.** It is asserted, with the reason. Where asserts are off, a call is refused instead when a time, a backlog, or a coder's range, low end, step or span, is not allowed, when the peer is not the host's, and when it answers a `Join` or refuses a payload too late. A refused call changes nothing, returns false, `NO_PEER`, zero or the code that NaN gets, and logs the same reason at Error. Null pointers, a coder's width and what `UdpSocket::send` asks for are only asserted.

## Adding it to a project

Add the repository as a submodule:

```
git submodule add https://github.com/V-KMilev/vkmNetwork.git modules/vkmNetwork
```

Then `add_subdirectory` it, after the two targets it needs and does not bring: `glm`, whose types are in its API, and `vkm_log` of [vkmLog](https://github.com/V-KMilev/vkmLog), which it logs through. The build stops and says so when one of them is missing. Link `vkm_network`, a static library that can also be linked into a shared library of your own. Include headers by the library's folder, and find everything in `Vkm::Network`:

```cpp
#include "vkm_network/host.h"
```

**Requirements:** C++17 and CMake 3.28, with GCC 15.2 or Clang 21.1.8, the versions that CI builds with (`ci/toolchain.json`), on Linux or Windows. The compiler must run as `g++` or `clang++`; clang-cl is refused. On Windows the library links Winsock (`ws2_32`) by itself.

| Option                    | Default | What                                                                            |
|---------------------------|---------|---------------------------------------------------------------------------------|
| `VKM_NETWORK_BUILD_TESTS` | `OFF`   | Builds `vkm_network_tests`: each test a CTest of its own, labeled `vkm_network` |

Asserts follow vkmLog's switch, `VKM_LOG_ASSERTS`, or the build type when that is not set.

## Headers

Each header is under `vkm_network/`. The library's own headers are under `vkm_network/detail/`, and no program includes them.

| Header         | What                                                                                                            |
|----------------|-----------------------------------------------------------------------------------------------------------------|
| `host.h`       | `Host`, its `Event`s, `PeerId` and `NO_PEER`                                                                    |
| `guest.h`      | `Guest` and its `Event`s                                                                                        |
| `link.h`       | What both ends share: the limits on payloads, messages and reads, the time-outs, `Link`, `Refusal` and `Ending` |
| `udp_socket.h` | `UdpSocket`                                                                                                     |
| `address.h`    | `Address`, with `resolve`, `parsePort` and `toString`                                                           |
| `bit_stream.h` | `BitWriter` and `BitReader`                                                                                     |
| `quantize.h`   | `toSigned`, `fromSigned`, `toFixed`, `fromFixed`, `fixedBits`, `writeRotation` and `readRotation`               |

## Tests

`VKM_NETWORK_BUILD_TESTS` builds the library's suite, in `tests/`. It uses [vkmTest](https://github.com/V-KMilev/vkmTest), so add its target `vkm_test` before the library. Each test is a `TEST("what works")` in `tests/<topic>.cpp`. It becomes a CTest named `vkm_network: <what works>` and runs in a process of its own. In a project that calls `enable_testing()`, run them with `ctest -L vkm_network`, and add `-C <config>` under a multi-config generator. They use only the loopback.

Beside them, CTests check the library itself: its includes, the names in its public headers, its CMake as a consumer builds it, and that the built library defines no float function of glm's or the standard library's.

## License

vkmNetwork is source-available under the [vkmEngine License](LICENSE), the engine's own, which holds for each vkm library used alone. [CONTRIBUTING.md](CONTRIBUTING.md) says how a change is shared.
