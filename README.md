# vkmNetwork

A UDP transport for a game: a `Host` that guests join and a `Guest` that joins one, each owning a connection's whole life - the join and its proof, the token on every datagram, numbering, acknowledgement, round trip and loss, messages that arrive once and in order either way, goodbye and time-outs; a non-blocking socket and an IPv4 address; a bit stream; and the coders that turn a float into bits the same way on every machine. It knows nothing of what a game sends: no message types of its own past the join, no snapshots, no scene.

## Conventions

- **UDP: a sender puts what still matters in its next payload,** its state as it is now. Messages ride every packet, as many as fit, until acknowledged.
- **A datagram is at most 1200 bytes** (`UdpSocket::MAX_DATAGRAM`), a payload at most `MAX_PAYLOAD` of them: one past it is refused, not split.
- **A guest proves its address before the host keeps anything for it**, by echoing a token, and every datagram after carries that token, checked before anything else reads it. **The token is not encryption.** It proves an address hears what is sent to it; it hides nothing and signs nothing past that.
- **Two builds always refuse each other readably.** A guest says the application's protocol in its Hello; one speaking another, or at another version of the wire, is refused, and the Hello, the Challenge and the Refuse read alike at every version.
- **The wire is the same on every machine, with the library built as its own CMake builds it:** little-endian, the bit stream packing least significant bit first, and every float operation of the library compiled in its own sources, with fused multiply-add and fast-math off (`-fno-fast-math -ffp-contract=off`) after any flag the consumer's build gives them. No public header computes with a float (`writeF32` and `readF32` copy its bits), and the sources compute with none of glm's or the standard library's inline functions on a float, of which the linker could take a consumer's copy. That CMake adds no link-time optimization, and a consumer that adds it is outside this: GCC then compiles the library's code again inside the consumer's, under the consumer's options, and on a target with fused multiply-add its C++ default, `-ffp-contract=fast`, can change what goes on the wire. A program linked with `-ffast-math` may still flush subnormal floats to zero, for the whole process: the compiler links start-up code that sets it.
- **Time is handed in,** once a frame: `update(seconds)`, then `poll` until it answers false, then the sends. A peer's time-out, the keep-alive and the Hello said again count only the seconds `update` is given, not time that passes between its calls: the time-out falls due once the silence passes it, counting at most `MAX_SILENCE_PER_UPDATE` of each update, and the keep-alive and the Hello once their seconds are reached. A host and a guest that join, trade payloads and messages, keep each other alive and part by `drop`, `leave` and `close` leave no thread of theirs running between their calls.
- **A float a call takes as a quantity - a time, and a coder's range, low end, step and span - is finite and in the range its doc gives,** asserted. The value a coder takes may be any float, each saying what NaN and the infinities become.
- **Where asserts do not run, a call given such a float out of its range, a peer not the host's, or a Join or a payload out of turn is refused:** it changes nothing, answers false, `NO_PEER`, zero or the code NaN gets, and logs why at Error, in its assert's words.

## A host and a guest

```cpp
using namespace Vkm::Network;

Host host;
if (!host.open(port, PROTOCOL)) ...  // 0 for a port the system picks
Host::Event event;                    // kept across frames: its buffers are reused
host.update(frameSeconds);
while (host.poll(event)) {
    switch (event.kind) {
        case Host::Event::Kind::Join:    // event.bytes are what the guest said in its Hello; answer it before the next poll, update or close
            if (wanted) peer = host.admit(event, welcome.data(), welcome.size());
            else        host.refuse(event, why.data(), why.size());
            break;
        case Host::Event::Kind::Payload: ...  // BitReader in(event.bytes.data(), event.bytes.size())
        case Host::Event::Kind::Message: ...  // once each, in order
        case Host::Event::Kind::Leave:   ...  // event.ending: a goodbye, or silence
    }
}
host.send(peer, payload.data(), payload.size());

Guest guest;
const Address to = Address::resolve("127.0.0.1:27750");
if (!to) ...  // names nowhere, which resolve() leaves to its caller to say
if (!guest.connect(to, PROTOCOL, hello.data(), hello.size())) ...
if (!guest.say(choice.data(), choice.size())) ...  // arrives once, after the Welcome
```

`docs/how-it-works.md` says what each piece does, and why.

## Requirements

C++17, GCC 15.2 or Clang 21.1.8, CMake 3.28: the versions CI builds with, from `ci/toolchain.json`; through `g++` or `clang++` (clang-cl is refused), on Linux or on Windows. On Windows it links Winsock (`ws2_32`).

## Use

Add it as a submodule and `add_subdirectory` it after the two targets it requires and does not vendor: `glm`, which crosses its API, and `vkm_log`, which it logs through. The build stops with the reason when either is missing.

```
git submodule add https://github.com/V-KMilev/vkmNetwork.git modules/vkmNetwork
```

The library is `vkm_network`, static and position-independent, for linking into a library of the consumer's own. Headers are included by the library's folder: `#include "vkm_network/host.h"`; everything is in `Vkm::Network`.

| Option                    | Default | What                                                                            |
|---------------------------|---------|---------------------------------------------------------------------------------|
| `VKM_NETWORK_BUILD_TESTS` | `OFF`   | Builds `vkm_network_tests`: each test a CTest of its own, labeled `vkm_network` |

Its asserts follow vkmLog's one switch, `VKM_LOG_ASSERTS`, and otherwise the build type.

## What it holds

| Header         | What                                                                                                                                            |
|----------------|-------------------------------------------------------------------------------------------------------------------------------------------------|
| `host.h`       | `Host`: the end guests join, and its `Event`s                                                                                                   |
| `guest.h`      | `Guest`: the end that joins one, and its `Event`s                                                                                               |
| `link.h`       | What both share: `MAX_PAYLOAD`, the message limits, the read bound, the time-outs and the silence an update counts, `Link`, `Refusal`, `Ending` |
| `udp_socket.h` | `UdpSocket`: non-blocking, the same on Windows and Linux                                                                                        |
| `address.h`    | `Address`: an IPv4 host and a port; `resolve`, `parsePort`, `toString`                                                                          |
| `bit_stream.h` | `BitWriter` and `BitReader`                                                                                                                     |
| `quantize.h`   | `toSigned` (zero exact), `toFixed`, `fixedBits`, the smallest-three rotation coder                                                              |

Each is under `vkm_network/`; the library's own parts are under `vkm_network/detail/`, which no consumer includes: the datagram's layout, a conversation's channel, the connection's numbering, the reliable messages, the join token, the byte order, the sequence rule, SipHash and Winsock's headers.

## Tests

`tests/` holds the library's own suite, built with `VKM_NETWORK_BUILD_TESTS` on [vkmTest](https://github.com/V-KMilev/vkmTest), whose target `vkm_test` the consumer adds first: each test is `TEST("what works")` in `tests/<topic>.cpp`, a CTest named `vkm_network: <what works>` and run in a process of its own, so `ctest -L vkm_network` runs them in the consumer's tree, with `-C <config>` under a multi-config generator. They link the library and vkmTest alone, and talk on the loopback only. Beside them, CTests of the library itself: its includes, the names its public headers hold, its CMake as a consumer builds it, and, read from the built library, that it defines no function of glm's or the standard library's that computes with a float.

## License

vkmNetwork is source-available under the [vkmEngine License](LICENSE), the engine's own, which holds for each vkm library used alone. [CONTRIBUTING.md](CONTRIBUTING.md) says how a change is shared.
