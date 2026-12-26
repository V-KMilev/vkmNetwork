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

    std::optional<Channel> channel;             ///< Exists from connect() until this end is closed.
    std::vector<uint8_t>   hello;               ///< What each Hello carries, until the Welcome.
    bool                   welcomed     = false;
    double                 helloDue     = 0.0;  ///< Seconds until the Hello is repeated.
    double                 challengeDue = 0.0;  ///< Seconds until a Challenge is again answered at once.

    size_t backlog = GUEST_BACKLOG;  ///< The datagrams that each update lets poll() read.
    size_t reads   = 0;              ///< The ones that poll() may still read before the next update.

    std::vector<uint8_t> datagram;  ///< The last one received.
    std::vector<uint8_t> outgoing;  ///< The last one made.

    Heard heard;  ///< The last datagram's messages, handed on after its payload.

    bool payloadHandedOn = false;  ///< Whether refusePayload() can still take back the last poll()'s payload.
    bool saidTooLong     = false;  ///< Whether this connect logged a payload longer than MAX_PAYLOAD.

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

    bool challenged(const Address& from, const Prefix& prefix) {
        if (welcomed || datagram.size() < CHALLENGE_BYTES) return false;
        // Otherwise a forger could choose the token, and then refuse this end in the host's name.
        if (readLittleEndian<uint64_t>(&datagram[PREFIX_BYTES]) != channel->token()) return false;
        // The echo is the proof, not the address. A host bound to every address answers from the one its route back uses.
        channel->setPeer(from);
        channel->setToken(prefix.token);
        // Otherwise anyone who saw the token could make this end say Hello as fast as they send Challenges.
        if (challengeDue <= 0.0) {
            challengeDue = HELLO_SECONDS;
            sayHello();
        }
        return false;
    }

    bool refused(const Prefix& prefix, Event& event) {
        if (prefix.token != channel->token()) return false;
        if (datagram.size() < REFUSE_BYTES || datagram.size() > REFUSE_BYTES + MAX_PAYLOAD) return false;
        if (welcomed) {
            if (datagram[PREFIX_BYTES] != static_cast<uint8_t>(Refusal::Gone)) return false;
            event.kind   = Event::Kind::Leave;
            event.ending = Ending::Gone;
            close();
            return true;
        }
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
        // The Welcome says what this end has joined, so no Data is taken before it.
        if (!welcomed && kind == Kind::Data) return false;

        const size_t payloadAt = channel->take(datagram, prefix, event.acknowledged, heard);
        if (payloadAt == 0) return false;
        const auto payload = datagram.begin() + static_cast<std::ptrdiff_t>(payloadAt);

        switch (kind) {
            case Kind::Welcome:
                // A repeated Welcome, because a Hello crossed the first one.
                if (welcomed) return false;
                welcomed = true;
                std::vector<uint8_t>().swap(hello);
                // At once, so the host knows within a round trip that it may send.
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
            default:              return false;  // a kind only a guest sends, or one of another version
        }
    }

    // Only for a socket read empty, because otherwise the host's datagram may still wait.
    bool giveUp(Event& event) {
        if (!channel->timedOut()) return false;
        event.kind   = Event::Kind::Leave;
        event.ending = Ending::Silence;
        close();
        return true;
    }

    void keepAlive() {
        if (!welcomed && helloDue <= 0.0) sayHello();
        if (welcomed && channel->quiet()) sendOn(Kind::Data, nullptr, 0);
    }
};

Guest::Guest()
    : m_state(std::make_unique<State>())
{}

Guest::~Guest() {
    leave();
}

bool Guest::connect(const Address& host, uint32_t protocol, const uint8_t* hello, size_t size, size_t backlog) {
    VKM_ASSERT(hello || size == 0, "%zu bytes of hello are somewhere, not at null", size);
    if (!VKM_GUARD(backlog > 0, "a guest has room for at least one waiting datagram")) return false;
    leave();
    State& state = *m_state;
    state.saidTooLong = false;
    if (!host || !fitsPayload(size, state.saidTooLong) || !state.socket.open(0, backlog)) return false;

    state.channel.emplace(host, drawToken());
    state.protocol = protocol;
    state.backlog  = backlog;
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
    state.reads = state.backlog;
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
    while (state.reads > 0) {
        // A failed read counts as one too, and is not a socket read empty.
        if (!state.socket.receive(state.datagram, from) && !state.socket.lastReadFailed()) {
            if (state.giveUp(event)) return true;
            break;
        }
        --state.reads;
        if (state.take(from, event)) return true;
        // A datagram that was not taken may still bring new messages.
        if (state.handOnHeard(event)) return true;
    }
    state.keepAlive();
    return false;
}

void Guest::refusePayload() {
    State& state = *m_state;
    if (!VKM_GUARD(state.payloadHandedOn, "a guest refuses the payload the last poll() handed on")) return;
    state.channel->refuse();
}

uint16_t Guest::nextSequence() const {
    const State& state = *m_state;
    // Before the Welcome, the next number is for the answer to it.
    return state.welcomed ? state.channel->nextSequence() : Connection::NO_SEQUENCE;
}

bool Guest::send(const uint8_t* payload, size_t size) {
    State& state = *m_state;
    if (!state.welcomed || !fitsPayload(size, state.saidTooLong)) return false;
    // This send acknowledges the payload.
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
