# How vkmNetwork works

What happens behind each part of the library, and why it is built that way. The [README](../README.md) says what the library is and what it promises, and the headers document every call.

## The endpoints

A host has one conversation per peer, and a guest has one. A conversation is a `Channel`. It holds the connection, the messages waiting to go out, the place where messages come in, and the token that proves a datagram comes from the peer. All of it is made at once when the conversation starts, in `Guest::connect` and in `Host::admit`. So the messages of both ends are numbered from the beginning, and nothing of an earlier conversation is left over.

### Joining

1. **The guest says Hello.** It draws a random token and sends it with the number of the application's protocol and bytes for the application to check. It repeats an unanswered Hello every `Guest::HELLO_SECONDS`.
2. **The host answers with a Challenge.** The Challenge carries a token of the host's own ([the join token](#the-join-token)) and echoes the guest's. The host keeps nothing yet, and sends nothing else. A source address can be forged, so an address gets no other answer until it has shown that it hears. Otherwise a forged Hello could take the place of the real guest at that address, whose own Hellos would then be ignored.
3. **The guest says Hello again, with the host's token.** It takes the Challenge only when it echoes the token the guest holds.
4. **The host knows the address is real.** If the guest speaks another protocol or another version of the wire, the host refuses it, and logs this once per opening. Otherwise the application gets a `Join` event. It answers with `admit`, which makes the peer and sends a Welcome with the application's bytes, or with `refuse` and a reason.
5. **The guest answers its Welcome at once,** with an empty payload. The host then knows within a round trip that it may send. Until that first packet comes, the host sends the Welcome again for each Hello the guest repeats, and `send` to that guest is refused, because a guest takes no Data before its Welcome.

### What a forger cannot do

- **The address of a Challenge does not matter.** A host that is bound to every address answers from the one its route back uses, and that may not be the one the guest was given. The guest therefore takes a Challenge from any address and talks to that address from then on. The echo of its token is the proof.
- **The guest takes a Refuse only when it carries the token the guest holds.** Someone who never saw its Hello can neither give it a token nor refuse it.
- **A guest answers a Challenge at once at most once in `Guest::HELLO_SECONDS`.** A later one waits for the next Hello. Otherwise anyone who saw a token could make the guest send Hellos as fast as they send Challenges.
- **After the join, every datagram carries the token,** and an end checks it before the connection sees the datagram. A datagram the connection takes moves its window and confirms packets. Without the check, one forged from the peer's address with a number far ahead would make the connection refuse every real one after it.

### Leaving

A conversation ends with a Goodbye, from `Guest::leave`, `Host::drop` or `Host::close`. A Goodbye carries no messages, and what was not confirmed by then is lost.

It also ends with silence, when no packet of the peer has been taken for longer than its time-out. That is `TIMEOUT_SECONDS`, or what `Host::setTimeout` allows a peer that is known to be busy. An end that has sent nothing for `KEEPALIVE_SECONDS` sends an empty payload, so silence means that a peer is gone and not only quiet.

**A guest that the host has given up on hears so with its next packet.** A program that stood still for a while, as on a sleeping computer, does not know that it was given up on. A host that gets a Data from an address where it has no peer answers with a Refuse, and the guest's conversation then ends with `Ending::Gone`. It is the same when the host was opened anew, or when its Goodbye was lost. The host keeps nothing for that address. The answer is shorter than any Data, so nobody can make a host flood somebody else.

### The backlog

`Host::open` and `Guest::connect` take one number, the backlog: how many datagrams may wait between two `update`s. The socket asks the system for room for that many full datagrams, and each `update` lets `poll` read that many. So a sender does not decide what a frame costs. Every datagram counts, also one that is dropped.

Only the application knows the number. It is the peers, times what each sends a second, times the longest frame that is to lose nothing. The defaults assume that each peer sends `PEER_SENDS_PER_SECOND` and that a caller goes at most `SECONDS_BETWEEN_UPDATES` between updates, 64 and a quarter of a second, with 32 peers at a host and the one host at a guest. The system may give less room. The first socket of a process that gets less logs it, and no other, as every one would say the same: Linux gives at most `net.core.rmem_max`, which a server of many players may have to raise.

A silent peer is given up on only once the socket is read empty, because until then its datagram may still wait behind others. A read that fails counts against the backlog too, and is not read empty. So while more than the backlog arrives in every update, or every read fails, an end gives up on nobody. It sends its keep-alives all the same.

## The datagram

Every datagram starts with the same twelve bytes, little-endian: the tag `vn`, the version of the wire, the kind and a token. One that does not start with the tag does not come from an endpoint and is dropped unread.

| Kind      | After the twelve bytes                                                                                                                              | The token is                          | Read by       |
|-----------|-----------------------------------------------------------------------------------------------------------------------------------------------------|---------------------------------------|---------------|
| Hello     | the protocol (`u32`), then the guest's bytes, at most `MAX_PAYLOAD`                                                                                 | the guest's, or that of the Challenge | every version |
| Challenge | the token of the Hello it answers (`u64`)                                                                                                           | the one for the guest's next Hello    | every version |
| Refuse    | the refusal (`u8`: 1 for another protocol, 2 for the host's own, 3 for a guest that it does not have), then the host's bytes, at most `MAX_PAYLOAD` | that of the Hello or the Data         | every version |
| Welcome   | the connection's header (8 bytes), the newest message taken (`u16`), the messages, then the host's bytes                                            | the conversation's                    | this version  |
| Data      | the same, with the payload in place of the host's bytes; it is empty in a keep-alive                                                                | the conversation's                    | this version  |
| Goodbye   | the same, with no messages and no payload                                                                                                           | the conversation's                    | this version  |

The messages are bits, padded to a whole byte, and the payload follows them. A payload is framed by at least 23 bytes, so `MAX_PAYLOAD` is 1177. The payload gets its room first, and the messages take what is left. A payload of `MAX_PAYLOAD` leaves no room for any.

A Hello, a Challenge or a Refuse that is shorter than its layout is dropped unread, and so is a Hello or a Refuse with more than `MAX_PAYLOAD` bytes. No endpoint sends one.

## The socket

`UdpSocket` does not block, so a frame never waits for the network, and one socket serves every peer. Each `receive` takes one datagram. One that cannot be used it hands on empty, so that it still counts against the caller's limit on reads. A read that fails returns false like a socket read empty, and `lastReadFailed` tells the two apart.

**`MAX_DATAGRAM` is 1200 bytes.** That fits the smallest path MTU worth designing for, with room for the IP and UDP headers. A longer datagram would be split on the way, and it is lost whole when one piece is.

The socket logs a datagram that it refuses or drops for its size or its sender only once, because otherwise a sender would decide how much is logged.

On Windows, when a peer answers with ICMP "port unreachable", the next read on the socket would fail. One dead peer would cut short the reads of the live ones, so the socket turns that report off.

## The connection

Each conversation's `Connection` writes a header of 8 bytes on every Welcome, Data and Goodbye. It holds the packet's sequence number, the newest sequence heard from the peer, and one bit for each of the 32 before that one. These acknowledgements measure the round trip, and tell a sender what its peer has.

- **A packet that is no newer than one already seen is refused,** and so is a copy. Otherwise a receiver would mix two moments. Sequences are 16 bits and wrap, and `isNewerSequence` compares them across the wrap.
- **Sequence 0 is never sent,** neither first nor after a wrap. A header can then use it to say "nothing heard". A packet that carries it as its number is refused.
- **Each packet is confirmed at most once.** An end remembers when it sent each packet for as long as a header can still name it, which is until a packet more than 32 after it is confirmed. So a confirmation that comes late is still reported and timed. Only after 32767 packets that the peer did not confirm are the older half of them forgotten.
- **`Guest::refusePayload()` undoes what the payload did to the window.** A sender may read an acknowledgement as "my payload was taken". So a payload that the receiver could not decode must count as not seen, and then the sender sends its content again.
- **The round trip is timed on the newest packet that a datagram confirms.** That one waited least at the peer for the peer's next send. If the older ones were timed too, an end that sends more often than its peer would read the trip too long, by up to the time between two sends of the peer.
- **The round trip and its variation are smoothed as RFC 6298 says.** The first trip above zero is taken as it is, with half of it as the variation. A later one counts for an eighth, and its error for a quarter. Those shares are meant for one measurement in each round trip. When packets come closer together, each one counts for the part of a trip since the last measurement, by the shorter of its trip and the smoothed one. So the smoothed trip follows time and not how often an end sends, and the short trips after a stall bring it down as fast as they come.
- **One `update` adds at most `KEEPALIVE_SECONDS` of silence.** A peer that lives sends at least once in that time. So one look that finds nothing is evidence of one missed keep-alive, however long this end's frame was. A peer is given up on only when more than five looks in a row found nothing.

## Messages: once, in order

`say` gives a message to the outbox, which numbers it and keeps it until the other end confirms it. Every datagram of the conversation says which message its sender took last, and that confirms every message up to it.

Every packet carries the oldest waiting messages, in order, as many as fit beside its payload. A message therefore travels in packet after packet until it is confirmed, and no timer decides when to send it again.

The inbox hands on only the next message in order. It takes it from whichever datagram brings it, even one that the connection refuses as old. It skips a copy. It drops a message that comes after a gap, and the sender sends that one again, because it always starts from the oldest one not confirmed. A message that a guest says before its Welcome waits for the Welcome.

- **At most 32767 messages wait to be confirmed.** A 16-bit number that is further ahead would read as an older one, and an acknowledgement of it would confirm nothing. One more message is refused, and the caller decides what to drop. A peer that never confirms a message can make the other end keep that many, each of at most `MAX_MESSAGE_BYTES`.
- **An inbox hands on at most 127 messages between two acknowledgements it sends.** That is the most that one packet counts. A sender always starts at the oldest message not confirmed, so one that keeps the rules brings no more new ones. A peer that breaks them, and sends packet after packet of new messages, then costs the receiver no more.
- **A datagram whose messages do not decode is dropped together with its payload,** and this is logged once per conversation. The messages before the fault were handed on.

## The join token

The token in a host's Challenge is **stateless**: the host can check it without keeping anything. It is the SipHash-2-4 of the guest's address and of the current window, under a key that the host draws when it opens. A flood of forged Hellos costs the host a few hashes and a Challenge each, and fills no table that a real guest would need.

A window is as long as a guest tries to join, `TIMEOUT_SECONDS`. A token proves its address during its window and the next one, and a guest whose token has lapsed gets a new one in its next round trip. A host that is opened again draws a new key, so no token from before proves anything.

## The bit stream and the coders

`BitWriter` packs each field into exactly its width, least significant bit first, so a packet has the same bytes on every machine.

**`toSigned` codes zero exactly.** If zero came back half a step off, a rotation would tilt, a body at rest would drift, and a stick would creep. So each side of zero has one code fewer than half of them, and the middle code is zero.

**`writeRotation` sends three components of a quaternion** and the index of the largest, which takes two bits. The three are each within +/- 1/sqrt(2). The largest follows from the length, which is 1, and it is made positive, because q and -q are the same rotation. The error is an angle, so the width decides how far the end of a long object may be off.

**`toFixed` and `fixedBits` code a value on a grid** that starts at a low end. How far the grid reaches and how fine it is, the caller decides.

### The same bits on every machine

The coders give the same codes on every machine when the library is built by its own CMake, without link-time optimization.

- **They use only operations that IEEE 754 rounds exactly:** +, -, *, /, `sqrt`, `llround` and comparisons.
- **They are compiled only in the library's own sources,** with `-fno-fast-math -ffp-contract=off` after any flag of the consumer's. No public header computes a float that goes on the wire: `writeF32` and `readF32` only copy its bits.
- **They call no inline float function of glm or the standard library.** The linker could take a consumer's copy of such a function, compiled under the consumer's flags. The rest of the library keeps to this too, and a test reads the built library to check it.

Two things in a consumer's build can still reach them:

- **Link-time optimization.** GCC then compiles the library's code again inside the consumer's, with the consumer's options. On a target with fused multiply-add, its C++ default is `-ffp-contract=fast`, which can change what goes on the wire.
- **Linking the program with `-ffast-math`.** The compiler then links start-up code that flushes subnormal floats to zero for the whole process.
