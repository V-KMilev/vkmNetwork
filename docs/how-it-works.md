# How vkmNetwork works

What each piece of the transport does, and why. The [README's conventions](../README.md#conventions) are what it promises, and the headers say how to call it.

## The endpoints

A `Host` takes guests on a port; a `Guest` joins one. Each owns its socket, and the host one conversation per peer, a `Channel`: the connection, an outbox and an inbox, and the token that proves a datagram the peer's. A channel is made whole when its conversation starts, at `Guest::connect` and at `Host::admit`, so an outbox always starts with the inbox it sends to, and nothing of one conversation is left to the next.

The join, which no datagram can skip:

1. The guest draws a token and says Hello with it: the application's protocol, and bytes for the application to vet.
2. A host that cannot prove the token answers with a Challenge alone, carrying a token of its own (the join token, below) and echoing the Hello's, and keeps nothing. A source address is forgeable, so nothing else goes to an address until it has shown it hears: a refusal sent sooner would let a forged Hello turn a real guest away.
3. The guest takes a Challenge only when it echoes the token it holds, from whichever address it comes, and says Hello again at once with the Challenge's token, to that address from then on: a host bound to every address answers from the one its route back takes, which need not be the one it was named by. Within `Guest::HELLO_SECONDS` of a Challenge it answered so, another waits for the next Hello, so whoever saw a token cannot have the guest say Hello as fast as it sends Challenges. A forger who never saw its Hello can neither give it a token nor refuse it, as a Refuse too is taken only carrying the token held.
4. A proven Hello speaking another protocol, or at another version of the wire, is refused by the host, said once an opening; any other is handed on as a `Join`, and the application answers with `admit`, which makes the peer and sends a Welcome with its bytes, or `refuse`, with its reason. Until the guest's first packet shows the Welcome arrived, each Hello it repeats is answered with the Welcome again, and the host's `send` to it is refused: a guest takes no Data before its Welcome. The guest answers its Welcome at once with an empty payload, so its host hears in a round trip that it may send.

An unanswered Hello is said again every `Guest::HELLO_SECONDS`. Once joined, every datagram carries the token, and an endpoint checks it before the connection sees the datagram: accepting one moves the connection's window and confirms its acknowledgements, so one forged from the peer's address, numbered far ahead, would refuse every real one after it.

A conversation ends with a Goodbye, from `Guest::leave`, `Host::drop` or `Host::close`, or with silence: a peer leaves once no packet of its has been taken for longer than its time-out (`TIMEOUT_SECONDS`, or what `Host::setTimeout` allows one known to be busy). An end that has sent nothing for `KEEPALIVE_SECONDS` sends an empty payload, so silence means gone, not idle. A Goodbye carries no messages: what is not yet acknowledged goes with the end that leaves.

`poll` reads at most `MAX_READS_PER_UPDATE` datagrams between two `update`s, so a sender cannot choose what a frame costs; a datagram dropped unread, whatever the reason, counts against that bound too. Only once the socket is empty, or the bound reached, are the silent given up on, so a datagram waiting in the socket is heard before its sender is given up on, unless more wait than the bound reads. Bytes past `MAX_PAYLOAD` given to send are refused, said once an opening (a host's `open`, a guest's `connect`), as the socket refuses an oversized datagram.

## The datagram

Every datagram opens with the same twelve bytes, little-endian: the tag `vn`, the version of the wire, the kind and a token. A datagram that does not open with the tag is no endpoint's, and dropped unread.

| Kind      | Past the twelve bytes                                                                                                         | Read at       |
|-----------|-------------------------------------------------------------------------------------------------------------------------------|---------------|
| Hello     | the protocol (`u32`), then the hello's bytes, at most `MAX_PAYLOAD`; the token the guest's                                    | every version |
| Challenge | the token of the Hello it answers (`u64`); the token the one the guest says Hello with next                                   | every version |
| Refuse    | the refusal (`u8`: 1 another protocol, 2 the host's own), then the host's bytes, at most `MAX_PAYLOAD`; the token the Hello's | every version |
| Welcome   | the connection's header (8), the newest message taken (`u16`), the messages, then the welcome's bytes                         | this version  |
| Data      | the same, then the payload; an empty one is a keep-alive                                                                      | this version  |
| Goodbye   | the same, with no messages and no payload                                                                                     | this version  |

The messages are bits padded to a byte, the payload whole bytes after them: 23 bytes frame a payload at least, so `MAX_PAYLOAD` is 1177. A payload's room is set aside before the messages are chosen, so they take only the room it leaves: a payload of `MAX_PAYLOAD` leaves room for none.

A Hello, a Challenge or a Refuse shorter than its layout, or a Hello or a Refuse carrying more than `MAX_PAYLOAD` bytes, is dropped unread: no endpoint sends one.

## The socket

`UdpSocket` is non-blocking, so a frame never waits on the network, and one socket serves every peer. `receive` takes one datagram a call; one it hands on empty - one that is empty, oversized, or from the null address, where no answer can go - still counts against the caller's bound.

**`MAX_DATAGRAM` is 1200 bytes,** inside the smallest path MTU worth designing for, with room for the IP and UDP headers: a datagram a path must fragment is lost whole when one fragment is. A datagram refused or dropped for its size or its sender is said once a socket on its log, never at the rate they come. On Windows a peer's ICMP "port unreachable" would fail the next read, so a dead peer would cut a live one's reads short; the socket turns that report off.

`Address` is an IPv4 host and a port; `resolve` reads one from text, through the system's resolver for a name.

## The connection

Each conversation's `Connection` writes an 8-byte header on every datagram past the join: its sequence, the newest sequence heard from the peer, and a bitfield of the 32 before that. An acknowledgement is for measuring the round trip and telling a sender what its peer holds: each `Payload` event lists which of the receiver's packets it confirms, by the numbers `nextSequence` named before they went.

- **A packet no newer than one already seen is refused**, a copy too, or a receiver would mix two moments. Sequences are 16 bits and wrap: past half the space apart, older is the safe reading.
- **Sequence 0 is never sent**, on the first packet or after a wrap, so a header can say "nothing heard" and a peer that has heard nothing acknowledges nothing; a packet numbered with it is refused.
- **Each acknowledgement is reported at most once.** The 255 packets sent most recently are remembered until acknowledged, each with when it went out; one older than that is neither timed nor reported.
- **`Guest::refusePayload()` takes back the window the payload it refuses moved.** A sender may read an acknowledgement as its payload taken, so a payload the receiver could not decode must be un-seen and said again.
- **The round trip is timed on the newest packet each datagram newly acknowledges,** the one that waited least at the peer for its next send: timing the older ones too, an end that sends more often than its peer would read the trip long by up to the peer's send interval. The trip and its variation are smoothed: the first measurement above zero is taken whole, then a tenth of each after it, so one trip out of line barely moves them.
- **One `update` adds at most `MAX_SILENCE_PER_UPDATE` of silence.** A frame this end spent stalled - a load, a long frame - is its own, not the peer's, whose packets wait in the socket.

## Messages: once, in order

`say` keeps a message for the other end; the outbox numbers it and keeps it until the other end says it has every one up to it, which every datagram says of its inbox. Every packet carries the oldest messages kept, as many as fit the room its payload leaves, in order: a message keeps riding packets until it is acknowledged - redundancy, not a retransmit timer. The inbox hands on only the next in order, from whichever datagram carries it, a copy or one the connection refuses as old included; a copy is skipped, and one past a gap is dropped for the sender to say again, which it does, as it starts from what is unacknowledged. A guest's message said before its Welcome waits for it.

- At most `MESSAGE_WINDOW` wait unacknowledged; a `say` past it is refused, and the caller decides what to drop. Small against the 16-bit numbering, so a cumulative acknowledgement is never ambiguous.
- An inbox hands on at most `MESSAGE_WINDOW` between two acknowledgements it sends, so a peer sending packet after packet of messages costs the receiver no more than one keeping up.
- A datagram whose messages do not decode is taken no further, its payload with it, said once a conversation: the ones before the fault were handed on.

## The join token

The host's Challenge token is **stateless** - SipHash-2-4 of the address and a window of ten seconds under a key drawn as the host opens - so a flood of forged Hellos costs a few hashes and a Challenge each, and keeps nothing that would crowd out a real join. A token proves its address for its window and the next; a host opened again draws a new key, so no token of an opening before proves a join. `admit` and `refuse` answer only the `Join` the last `poll` handed on, before the next `update`, `poll` or `close`, so a token is proven at the clock it is answered at: one held longer may name a guest that has given up, holds another token or holds a seat by then, and its next Hello asks again.

## The bit stream and the coders

`BitWriter` packs each field into exactly its width, least significant bit first, so a packet's bytes are the same on every machine.

The coders turn floats into codes the same way on every machine where the library is built as its own CMake builds it, without link-time optimization (README, "Conventions"): they use only what IEEE 754 rounds exactly (+, -, *, /, `sqrt`, `llround`, comparisons), compiled in the library's own sources with fused multiply-add and fast-math off, after any flag the consumer's build gives them. Two of their properties are load-bearing:

- **Zero is exact for every signed field** (`toSigned`). Off by half a step, a rotation tilts, a body at rest drifts and a stick creeps; so a signed field spends one code fewer than half its codes each side, and the middle one is zero.
- **A rotation is its three smallest components** (`writeRotation`), each within +/- 1/sqrt(2), and a two-bit index of the largest, which is recovered from the unit length and made positive, since q and -q are the same rotation. Its error is an angle, so the width a caller gives it decides how far the far end of a long thing may lift.

`toFixed` and `fixedBits` carry a value on a grid from a low end; what the grid is - how far a world reaches, how fine - is the caller's.
