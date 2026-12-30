# Changelog

Notable changes to vkmNetwork, newest first. Each release is tagged `vX.Y.Z`.

## 1.1.0

- **A guest hears that it is gone.** A program that stood still for longer than its time-out, as on a sleeping computer, went on sending to a host that did not know it any more, and ended later with `Ending::Silence`, as if the host were gone. The host now answers it, and the guest's conversation ends with `Ending::Gone`.

If your code names every `Ending` or every `Refusal` in a `switch`, give it a case for `Gone`. Guests and hosts of 1.0.0 and 1.1.0 can play together, and one of 1.0.0 ends as before.

## 1.0.0

The first release: the connections between the players of a game. One program opens a `Host`, the others join it with a `Guest`, and the library carries bytes between them over UDP, the same way on Windows and Linux. It does not know what the bytes mean. `vkm_network` is a static library that uses your project's `glm` and `vkm_log`. The [README](README.md) has a first program, and [how it works](docs/how-it-works.md) explains the reasons and lists what goes on the wire.

- **Joining.** A guest must show that it receives what is sent to its address before the host keeps anything for it. The application then admits or refuses it, and sees what the guest sent along. A guest that speaks another protocol, or another version of the wire, is refused with a reason.
- **Two ways to send.** `send` sends a payload once, for what changes every frame. `say` sends a message that arrives once and in order, for what must not be lost.
- **What arrived.** Each payload event lists your own sends that the other end has confirmed. `link` tells the round trip, how much it varies, and how many of the other end's packets were taken and missed since the connection began. The loss over any span is the missed share of what both counts grew by in it.
- **Leaving.** A peer leaves when it says goodbye, or when nothing came from it for longer than its time-out (`TIMEOUT_SECONDS`, or what `Host::setTimeout` allows). One long frame counts as one missed keep-alive, and a peer is given up on only once the datagrams that wait have been read.
- **As much as you expect.** You say how many datagrams may wait between two updates, the **backlog**, when you open a host or connect a guest. An update reads that many and no more, so a flood cannot hold a frame. A host's default is for 32 peers, and a guest's for its one host.
- **The socket.** A `UdpSocket` never makes a frame wait. `Address::resolve` reads an IPv4 address and its port from text.
- **Small packets.** `BitWriter` gives each value exactly the bits that it needs, and `BitReader` reads them back. A damaged packet can be read safely. A float and a double can go with their exact bits (`writeF32`, `writeF64`). A reader can begin at any bit where another one stood (`bitCount`), so one part of a packet can be read again by itself.
- **Floats in a few bits.** `toSigned`, `toFixed` and `writeRotation` turn a number or a rotation into a few bits, and give the same bits on every machine. Zero comes back from `toSigned` as exactly zero.

What your code must do:

- **Once in each frame, call `update` with the seconds that passed,** and then `poll` until it returns false. Only `update` moves the library's clock.
- **Answer a `Join` event with `admit` or `refuse`** before the next `poll`, `update` or `close`.
- **Keep a payload within `MAX_PAYLOAD`,** 1177 bytes, and a message within `MAX_MESSAGE_BYTES`, 255. A longer one is refused, not split. Any number of messages up to 32767 can wait to be confirmed.
- **Give a large server its backlog:** the number of its peers x the packets that each sends in a second x the longest frame that is to lose nothing. The system must allow the room for it: on Linux, `net.core.rmem_max` is the most a socket gets. The first socket of a process that gets less logs it.
- **Send nothing secret as it is.** Every datagram shows that its sender receives what is sent to its address, but the library hides and signs nothing.
- **Build without link-time optimization** and link without `-ffast-math`, if every machine must get the same bits.
- **Build with GCC 15.2 or Clang 21.1.8,** C++17 and CMake 3.28, on Linux or Windows.
