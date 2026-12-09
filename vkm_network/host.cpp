#define VKM_LOG_CATEGORY "NET"

#include "vkm_network/host.h"

#include <utility>

#include "vkm_log/assert.h"
#include "vkm_log/logger.h"

#include "vkm_network/udp_socket.h"
#include "vkm_network/detail/channel.h"
#include "vkm_network/detail/join_cookie.h"
#include "vkm_network/detail/little_endian.h"
#include "vkm_network/detail/wire.h"

namespace Vkm::Network {

namespace {

struct Peer {
    PeerId               id       = NO_PEER;
    Channel              channel;
    std::vector<uint8_t> welcome;           ///< Said again to each Hello the guest repeats, until its first packet shows the Welcome arrived.
    bool                 answered = false;  ///< Whether that packet came.
};

void clear(Host::Event& event) {
    event.kind   = Host::Event::Kind::Join;
    event.peer   = NO_PEER;
    event.from   = Address{};
    event.ending = Ending::Goodbye;
    event.bytes.clear();
    event.acknowledged.clear();
}

} // namespace

struct Host::State {
    UdpSocket  socket;
    uint32_t   protocol = 0;
    JoinCookie cookie;  ///< Made afresh at each open(), so no token of an opening before proves a join.

    std::vector<std::unique_ptr<Peer>> peers;
    PeerId                             nextPeer = 1;

    size_t reads = MAX_READS_PER_UPDATE;  ///< Datagrams poll() may still read this update.

    std::vector<uint8_t> datagram;  ///< The one last received.
    std::vector<uint8_t> outgoing;  ///< The one last framed.

    Heard  heard;                ///< The messages the last datagram carried, handed on after its payload.
    PeerId heardFrom = NO_PEER;  ///< Whose they are.

    Address  joinFrom;       ///< Where the Join the last poll() handed on came from, until it is answered; null while none waits.
    uint64_t joinToken = 0;  ///< Its token, which admit() and refuse() answer with.

    bool saidProtocol = false;  ///< Whether a guest of another protocol was said: once an opening, as anyone can send one.
    bool saidTooLong  = false;  ///< Whether bytes past MAX_PAYLOAD were refused: once an opening.

    Peer* find(PeerId id) {
        for (auto& peer : peers) {
            if (peer->id == id) return peer.get();
        }
        return nullptr;
    }

    // The peer an application's call names: null, logged with the call, when it is not this host's.
    Peer* named(PeerId id, const char* call) {
        Peer* peer = find(id);
        const auto number = static_cast<unsigned long long>(id);
        if (!VKM_GUARD(peer, "%s() names one of this host's peers, not %llu", call, number)) return nullptr;
        return peer;
    }

    Peer* find(const Address& address) {
        for (auto& peer : peers) {
            if (peer->channel.peer() == address) return peer.get();
        }
        return nullptr;
    }

    void forget(PeerId id) {
        for (auto it = peers.begin(); it != peers.end(); ++it) {
            if ((*it)->id != id) continue;
            peers.erase(it);
            break;
        }
        if (heardFrom == id) heard.clear();
    }

    void sendOn(Peer& peer, Kind kind, const uint8_t* payload, size_t size) {
        peer.channel.frame(kind, payload, size, outgoing);
        socket.send(peer.channel.peer(), outgoing.data(), outgoing.size());
    }

    void challenge(const Address& to, uint64_t echo) {
        writePrefix(outgoing, Kind::Challenge, cookie.issue(to));
        outgoing.resize(CHALLENGE_BYTES);
        writeLittleEndian(&outgoing[PREFIX_BYTES], echo);
        socket.send(to, outgoing.data(), outgoing.size());
    }

    void refuse(const Address& to, uint64_t echo, Refusal refusal, const uint8_t* reason, size_t size) {
        writePrefix(outgoing, Kind::Refuse, echo);
        outgoing.push_back(static_cast<uint8_t>(refusal));
        if (size > 0) outgoing.insert(outgoing.end(), reason, reason + size);
        socket.send(to, outgoing.data(), outgoing.size());
    }

    bool handOnHeard(Event& event) {
        if (!heard.waiting()) return false;
        event.kind = Event::Kind::Message;
        event.peer = heardFrom;
        heard.handOn(event.bytes);
        return true;
    }

    bool hello(const Address& from, const Prefix& prefix, Event& event) {
        if (datagram.size() < HELLO_BYTES || datagram.size() > HELLO_BYTES + MAX_PAYLOAD) return false;

        // A seated guest says Hello again only when its Welcome was lost; another token from its address is not its.
        if (Peer* peer = find(from)) {
            if (prefix.token == peer->channel.token() && !peer->answered) {
                sendOn(*peer, Kind::Welcome, peer->welcome.data(), peer->welcome.size());
            }
            return false;
        }

        // A source address is forgeable: nothing but a Challenge goes to it until it echoes its token, and nothing is kept, so a forged Hello can turn no real guest away.
        if (!cookie.accepts(from, prefix.token)) {
            challenge(from, prefix.token);
            return false;
        }

        const uint32_t spoken = readLittleEndian<uint32_t>(&datagram[PREFIX_BYTES]);
        if (prefix.version != WIRE_VERSION || spoken != protocol) {
            if (!std::exchange(saidProtocol, true)) {
                LOG_WARNING(
                    "Refusing %s: it speaks protocol %u at version %u of the wire, this host %u at %u; "
                    "further ones this opening are not repeated",
                    from.toString().c_str(),
                    spoken,
                    prefix.version,
                    protocol,
                    WIRE_VERSION
                );
            }
            refuse(from, prefix.token, Refusal::Protocol, nullptr, 0);
            return false;
        }

        event.kind = Event::Kind::Join;
        event.from = from;
        event.bytes.assign(datagram.begin() + HELLO_BYTES, datagram.end());
        joinFrom  = from;
        joinToken = prefix.token;
        return true;
    }

    bool connected(const Address& from, const Prefix& prefix, Event& event) {
        Peer* peer = find(from);
        if (!peer || prefix.version != WIRE_VERSION) return false;

        heardFrom = peer->id;
        const size_t payloadAt = peer->channel.take(datagram, prefix, event.acknowledged, heard);
        if (payloadAt == 0) return false;

        if (!peer->answered) {
            peer->answered = true;
            std::vector<uint8_t>().swap(peer->welcome);
        }

        // Anything it said in its goodbye goes with it, as its seat does.
        if (prefix.kind == static_cast<uint8_t>(Kind::Goodbye)) {
            event.kind   = Event::Kind::Leave;
            event.peer   = peer->id;
            event.ending = Ending::Goodbye;
            forget(peer->id);
            return true;
        }

        event.kind = Event::Kind::Payload;
        event.peer = peer->id;
        event.bytes.assign(datagram.begin() + static_cast<std::ptrdiff_t>(payloadAt), datagram.end());
        return true;
    }

    bool take(const Address& from, Event& event) {
        heard.clear();
        Prefix prefix;
        if (!readPrefix(datagram, prefix)) return false;

        switch (static_cast<Kind>(prefix.kind)) {
            case Kind::Hello:   return hello(from, prefix, event);
            case Kind::Data:    return connected(from, prefix, event);
            case Kind::Goodbye: return connected(from, prefix, event);
            default:            return false;  // the host's own kinds, or another version's
        }
    }

    bool holds(const Event& join) const {
        return joinFrom && join.from == joinFrom;
    }

    bool sweep(Event& event) {
        for (auto& peer : peers) {
            if (!peer->channel.timedOut()) continue;
            event.kind   = Event::Kind::Leave;
            event.peer   = peer->id;
            event.ending = Ending::Silence;
            forget(event.peer);
            return true;
        }
        // Not before the Welcome arrived: a guest takes no Data until it has.
        for (auto& peer : peers) {
            if (peer->answered && peer->channel.quiet()) sendOn(*peer, Kind::Data, nullptr, 0);
        }
        return false;
    }
};

Host::Host()
    : m_state(std::make_unique<State>())
{}

Host::~Host() {
    close();
}

bool Host::open(uint16_t port, uint32_t protocol) {
    close();
    State& state = *m_state;
    if (!state.socket.open(port)) return false;
    state.protocol     = protocol;
    state.cookie       = JoinCookie();
    state.saidProtocol = false;
    state.saidTooLong  = false;
    return true;
}

void Host::close() {
    State& state = *m_state;
    for (auto& peer : state.peers) state.sendOn(*peer, Kind::Goodbye, nullptr, 0);
    state.peers.clear();
    state.heard.clear();
    state.joinFrom = Address{};
    state.socket.close();
}

void Host::update(float seconds) {
    if (!VKM_GUARD(isTime(seconds), "a host moves on by a finite time of zero or more, not %f", seconds)) {
        return;
    }
    State& state = *m_state;
    state.cookie.advance(seconds);
    for (auto& peer : state.peers) peer->channel.update(seconds);
    state.reads    = MAX_READS_PER_UPDATE;
    state.joinFrom = Address{};
}

bool Host::poll(Event& event) {
    State& state = *m_state;
    clear(event);
    state.joinFrom = Address{};
    if (state.handOnHeard(event)) return true;

    Address from;
    while (state.reads > 0 && state.socket.receive(state.datagram, from)) {
        --state.reads;
        if (state.take(from, event)) return true;
        // One not taken may still carry new messages: the inbox takes each from whichever datagram carries it.
        if (state.handOnHeard(event)) return true;
    }
    return state.sweep(event);
}

PeerId Host::admit(const Event& join, const uint8_t* welcome, size_t size) {
    VKM_ASSERT(welcome || size == 0, "%zu bytes of welcome are somewhere, not at null", size);
    State& state = *m_state;
    if (!VKM_GUARD(state.holds(join), "a guest is admitted from the Join the last poll() handed on")) {
        return NO_PEER;
    }
    if (!fitsPayload(size, state.saidTooLong)) return NO_PEER;
    state.joinFrom = Address{};

    auto peer = std::make_unique<Peer>(Peer{
        state.nextPeer++,
        Channel(join.from, state.joinToken),
        std::vector<uint8_t>(welcome, welcome + size),
        false
    });
    state.sendOn(*peer, Kind::Welcome, welcome, size);
    state.peers.push_back(std::move(peer));
    return state.peers.back()->id;
}

void Host::refuse(const Event& join, const uint8_t* reason, size_t size) {
    VKM_ASSERT(reason || size == 0, "%zu bytes of reason are somewhere, not at null", size);
    State& state = *m_state;
    if (!VKM_GUARD(state.holds(join), "a guest is refused from the Join the last poll() handed on")) {
        return;
    }
    if (!fitsPayload(size, state.saidTooLong)) return;
    state.joinFrom = Address{};
    state.refuse(join.from, state.joinToken, Refusal::Host, reason, size);
}

uint16_t Host::nextSequence(PeerId peer) const {
    const Peer* found = m_state->named(peer, __func__);
    // Before the peer's first packet a Welcome said again takes the number, and send() refuses.
    return found && found->answered ? found->channel.nextSequence() : Connection::NO_SEQUENCE;
}

bool Host::send(PeerId peer, const uint8_t* payload, size_t size) {
    State& state = *m_state;
    Peer*  found = state.named(peer, __func__);
    if (!found || !fitsPayload(size, state.saidTooLong) || !found->answered) return false;
    found->channel.frame(Kind::Data, payload, size, state.outgoing);
    return state.socket.send(found->channel.peer(), state.outgoing.data(), state.outgoing.size());
}

bool Host::say(PeerId peer, const uint8_t* bytes, size_t size) {
    Peer* found = m_state->named(peer, __func__);
    return found && found->channel.say(bytes, size);
}

void Host::drop(PeerId peer) {
    State& state = *m_state;
    Peer*  found = state.named(peer, __func__);
    if (!found) return;
    state.sendOn(*found, Kind::Goodbye, nullptr, 0);
    state.forget(peer);
}

void Host::setTimeout(PeerId peer, float seconds) {
    Peer* found = m_state->named(peer, __func__);
    if (!found) return;
    if (!VKM_GUARD(
        isTime(seconds) && seconds >= TIMEOUT_SECONDS,
        "a peer is allowed a finite TIMEOUT_SECONDS or more, not %f",
        seconds
    )) {
        return;
    }
    found->channel.setTimeout(seconds);
}

Link Host::link(PeerId peer) const {
    const Peer* found = m_state->named(peer, __func__);
    return found ? found->channel.link() : Link{};
}

uint16_t Host::localPort() const {
    return m_state->socket.localPort();
}

bool Host::isOpen() const {
    return m_state->socket.isOpen();
}

} // namespace Vkm::Network
