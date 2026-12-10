#define VKM_LOG_CATEGORY "NET"

#include "vkm_network/guest.h"

#include <optional>

#include "vkm_log/assert.h"
#include "vkm_log/logger.h"

#include "vkm_network/udp_socket.h"
#include "vkm_network/detail/channel.h"
#include "vkm_network/detail/join_cookie.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/wire.h"

namespace Vkm::Network {

namespace {

void clear(Guest::Event& event) {
    event.kind    = Guest::Event::Kind::Welcome;
    event.refusal = Refusal::Host;
    event.ending  = Ending::Goodbye;
    event.bytes.clear();
    event.acknowledged.clear();
}

} // namespace

struct Guest::State {
    UdpSocket socket;
    uint32_t  protocol = 0;

    std::optional<Channel> channel;             ///< From connect() until this end is closed.
    std::vector<uint8_t>   hello;               ///< Said until the Welcome.
    bool                   welcomed     = false;
    double                 helloDue     = 0.0;  ///< Seconds until the Hello is said again.
    double                 challengeDue = 0.0;  ///< Seconds until a Challenge has it said at once again.

    size_t reads = MAX_READS_PER_UPDATE;  ///< Datagrams poll() may still read this update.

    std::vector<uint8_t> datagram;  ///< The one last received.
    std::vector<uint8_t> outgoing;  ///< The one last framed.

    Heard heard;  ///< The messages the last datagram carried, handed on after its payload.

    bool payloadHandedOn = false;  ///< Whether the last poll() handed on a Payload, which refusePayload() takes back.
    bool saidTooLong     = false;  ///< Whether bytes past MAX_PAYLOAD were refused: once a connect.

    void close() {
        channel.reset();
        std::vector<uint8_t>().swap(hello);
        welcomed        = false;
        challengeDue    = 0.0;
        payloadHandedOn = false;
        heard.clear();
        socket.close();
    }

    void sendOn(Kind kind, const uint8_t* payload, size_t size) {
        channel->frame(kind, payload, size, outgoing);
        socket.send(channel->peer(), outgoing.data(), outgoing.size());
    }

    void sayHello() {
        writePrefix(outgoing, Kind::Hello, channel->token());
        outgoing.resize(HELLO_BYTES);
        writeLittleEndian(&outgoing[PREFIX_BYTES], protocol);
        outgoing.insert(outgoing.end(), hello.begin(), hello.end());
        socket.send(channel->peer(), outgoing.data(), outgoing.size());
        helloDue = HELLO_SECONDS;
    }

    bool handOnHeard(Event& event) {
        if (!heard.waiting()) return false;
        event.kind = Event::Kind::Message;
        heard.handOn(event.bytes);
        return true;
    }

    // The token the next Hello carries comes only from a Challenge echoing the one this end holds: else a forger could pick it, and refuse this end in the host's name.
    bool challenged(const Address& from, const Prefix& prefix) {
        if (welcomed || datagram.size() < CHALLENGE_BYTES) return false;
        if (readLittleEndian<uint64_t>(&datagram[PREFIX_BYTES]) != channel->token()) return false;
        // Its echo proves it saw the Hello, from wherever it comes: a host bound to every address answers from the one its route back takes, which need not be the one it was named by.
        channel->setPeer(from);
        channel->setToken(prefix.token);
        // Whoever saw the token could otherwise have Hellos said as fast as it sends Challenges.
        if (challengeDue <= 0.0) {
            challengeDue = HELLO_SECONDS;
            sayHello();
        }
        return false;
    }

    bool refused(const Prefix& prefix, Event& event) {
        if (welcomed || prefix.token != channel->token()) return false;
        if (datagram.size() < REFUSE_BYTES || datagram.size() > REFUSE_BYTES + MAX_PAYLOAD) return false;
        const bool byHost = datagram[PREFIX_BYTES] == static_cast<uint8_t>(Refusal::Host);
        event.kind    = Event::Kind::Refused;
        event.refusal = byHost ? Refusal::Host : Refusal::Protocol;
        event.bytes.assign(datagram.begin() + REFUSE_BYTES, datagram.end());
        close();
        return true;
    }

    bool connected(const Prefix& prefix, Event& event) {
        if (prefix.version != WIRE_VERSION) return false;
        const auto kind = static_cast<Kind>(prefix.kind);
        // Nothing but a Welcome or a Goodbye until the Welcome: it says what the seat is.
        if (!welcomed && kind == Kind::Data) return false;

        const size_t payloadAt = channel->take(datagram, prefix, event.acknowledged, heard);
        if (payloadAt == 0) return false;
        const auto payload = datagram.begin() + static_cast<std::ptrdiff_t>(payloadAt);

        switch (kind) {
            case Kind::Welcome:
                // Said again to a Hello that crossed it: the first was taken.
                if (welcomed) return false;
                welcomed = true;
                std::vector<uint8_t>().swap(hello);
                // Answered at once, so the host hears in a round trip that it may send.
                sendOn(Kind::Data, nullptr, 0);
                event.kind = Event::Kind::Welcome;
                event.bytes.assign(payload, datagram.end());
                return true;
            case Kind::Data:
                event.kind = Event::Kind::Payload;
                event.bytes.assign(payload, datagram.end());
                payloadHandedOn = true;
                return true;
            case Kind::Goodbye:
                event.kind   = Event::Kind::Leave;
                event.ending = Ending::Goodbye;
                close();
                return true;
            default:
                return false;
        }
    }

    bool take(const Address& from, Event& event) {
        heard.clear();
        Prefix prefix;
        if (!readPrefix(datagram, prefix)) return false;

        switch (static_cast<Kind>(prefix.kind)) {
            case Kind::Challenge: return challenged(from, prefix);
            case Kind::Refuse:    return refused(prefix, event);
            case Kind::Welcome:   return connected(prefix, event);
            case Kind::Data:      return connected(prefix, event);
            case Kind::Goodbye:   return connected(prefix, event);
            default:              return false;  // a guest's own kind, or another version's
        }
    }

    bool sweep(Event& event) {
        if (channel->timedOut()) {
            event.kind   = Event::Kind::Leave;
            event.ending = Ending::Silence;
            close();
            return true;
        }
        if (!welcomed && helloDue <= 0.0) sayHello();
        if (welcomed && channel->quiet()) sendOn(Kind::Data, nullptr, 0);
        return false;
    }
};

Guest::Guest()
    : m_state(std::make_unique<State>())
{}

Guest::~Guest() {
    leave();
}

bool Guest::connect(const Address& host, uint32_t protocol, const uint8_t* hello, size_t size) {
    VKM_ASSERT(hello || size == 0, "%zu bytes of hello are somewhere, not at null", size);
    leave();
    State& state = *m_state;
    state.saidTooLong = false;
    if (!host || !fitsPayload(size, state.saidTooLong) || !state.socket.open(0)) return false;

    // Drawn, so a Challenge or a Refuse forged by someone who never saw the Hello can neither echo it nor carry it.
    state.channel.emplace(host, drawToken());
    state.protocol = protocol;
    state.hello.assign(hello, hello + size);
    state.sayHello();
    return true;
}

void Guest::leave() {
    State& state = *m_state;
    if (!state.channel) return;
    state.sendOn(Kind::Goodbye, nullptr, 0);
    state.close();
}

void Guest::update(float seconds) {
    if (!VKM_GUARD(isTime(seconds), "a guest moves on by a finite time of zero or more, not %f", seconds)) {
        return;
    }
    State& state = *m_state;
    state.reads = MAX_READS_PER_UPDATE;
    if (!state.channel) return;
    state.channel->update(seconds);
    state.helloDue     -= seconds;
    state.challengeDue -= seconds;
}

bool Guest::poll(Event& event) {
    State& state = *m_state;
    clear(event);
    state.payloadHandedOn = false;
    if (state.handOnHeard(event)) return true;
    if (!state.channel) return false;

    Address from;
    while (state.reads > 0 && state.socket.receive(state.datagram, from)) {
        --state.reads;
        if (state.take(from, event)) return true;
        // One not taken may still carry new messages: the inbox takes each from whichever datagram carries it.
        if (state.handOnHeard(event)) return true;
    }
    return state.sweep(event);
}

void Guest::refusePayload() {
    State& state = *m_state;
    if (!VKM_GUARD(state.payloadHandedOn, "a guest refuses the payload the last poll() handed on")) return;
    state.channel->refuse();
}

uint16_t Guest::nextSequence() const {
    const State& state = *m_state;
    // Before the Welcome the number goes to the answer to it, and send() refuses.
    return state.welcomed ? state.channel->nextSequence() : Connection::NO_SEQUENCE;
}

bool Guest::send(const uint8_t* payload, size_t size) {
    State& state = *m_state;
    if (!state.welcomed || !fitsPayload(size, state.saidTooLong)) return false;
    // It carries the acknowledgement out: a payload handed on is refused before it or not at all.
    state.payloadHandedOn = false;
    state.channel->frame(Kind::Data, payload, size, state.outgoing);
    return state.socket.send(state.channel->peer(), state.outgoing.data(), state.outgoing.size());
}

bool Guest::say(const uint8_t* bytes, size_t size) {
    State& state = *m_state;
    return state.channel && state.channel->say(bytes, size);
}

Link Guest::link() const {
    const State& state = *m_state;
    return state.channel ? state.channel->link() : Link{};
}

uint16_t Guest::localPort() const {
    return m_state->socket.localPort();
}

bool Guest::isOpen() const {
    return m_state->channel.has_value();
}

} // namespace Vkm::Network
