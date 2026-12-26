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
    std::vector<uint8_t> welcome;           ///< Sent again for each Hello the guest repeats, until its first packet.
    bool                 answered = false;  ///< Whether the guest's first packet has come.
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
    JoinCookie cookie;  ///< Made anew by each open(), so a token from an earlier opening proves nothing.

    std::vector<std::unique_ptr<Peer>> peers;
    PeerId                             nextPeer = 1;

    size_t backlog = HOST_BACKLOG;  ///< The datagrams that each update lets poll() read.
    size_t reads   = 0;             ///< The ones that poll() may still read before the next update.

    std::vector<uint8_t> datagram;  ///< The last one received.
    std::vector<uint8_t> outgoing;  ///< The last one made.

    Heard  heard;                ///< The last datagram's messages, handed on after its payload.
    PeerId heardFrom = NO_PEER;  ///< Whose messages they are.

    Address  joinFrom;       ///< Where the last poll()'s Join came from. Null when there is none, or it was answered.
    uint64_t joinToken = 0;  ///< That Join's token, which the answer carries.

    bool saidProtocol = false;  ///< Whether this opening logged a guest with another protocol.
    bool saidTooLong  = false;  ///< Whether this opening logged bytes longer than MAX_PAYLOAD.

    Peer* find(PeerId id) {
        for (auto& peer : peers) {
            if (peer->id == id) return peer.get();
        }
        return nullptr;
    }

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

        // An admitted guest repeats its Hello until its Welcome arrives. One with another token is not from that guest.
        if (Peer* peer = find(from)) {
            if (prefix.token == peer->channel.token() && !peer->answered) {
                sendOn(*peer, Kind::Welcome, peer->welcome.data(), peer->welcome.size());
            }
            return false;
        }

        // A source address can be forged, so the host keeps nothing for it until it echoes its token. Otherwise a forged Hello could take the real guest's place.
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
        if (prefix.version != WIRE_VERSION) return false;
        Peer* peer = find(from);
        if (!peer) {
            // The guest still believes that it is in. The answer keeps nothing and is shorter than what it answers, so it cannot be used to flood another address.
            const bool isData = prefix.kind == static_cast<uint8_t>(Kind::Data) && datagram.size() >= CONNECTED_BYTES;
            if (isData) refuse(from, prefix.token, Refusal::Gone, nullptr, 0);
            return false;
        }

        heardFrom = peer->id;
        const size_t payloadAt = peer->channel.take(datagram, prefix, event.acknowledged, heard);
        if (payloadAt == 0) return false;

        if (!peer->answered) {
            peer->answered = true;
            std::vector<uint8_t>().swap(peer->welcome);
        }

        // An endpoint puts no messages in a goodbye. Any there are dropped with the peer.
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
            default:            return false;  // a kind only a host sends, or one of another version
        }
    }

    bool holds(const Event& join) const {
        return joinFrom && join.from == joinFrom;
    }

    // Only for a socket read empty, because otherwise the peer's datagram may still wait.
    bool giveUp(Event& event) {
        for (auto& peer : peers) {
            if (!peer->channel.timedOut()) continue;
            event.kind   = Event::Kind::Leave;
            event.peer   = peer->id;
            event.ending = Ending::Silence;
            forget(event.peer);
            return true;
        }
        return false;
    }

    void keepAlive() {
        // A guest takes no Data before its Welcome.
        for (auto& peer : peers) {
            if (peer->answered && peer->channel.quiet()) sendOn(*peer, Kind::Data, nullptr, 0);
        }
    }
};

Host::Host()
    : m_state(std::make_unique<State>())
{}

Host::~Host() {
    close();
}

bool Host::open(uint16_t port, uint32_t protocol, size_t backlog) {
    if (!VKM_GUARD(backlog > 0, "a host has room for at least one waiting datagram")) return false;
    close();
    State& state = *m_state;
    if (!state.socket.open(port, backlog)) return false;
    state.protocol     = protocol;
    state.backlog      = backlog;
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
    state.reads    = state.backlog;
    state.joinFrom = Address{};
}

bool Host::poll(Event& event) {
    State& state = *m_state;
    clear(event);
    state.joinFrom = Address{};
    if (state.handOnHeard(event)) return true;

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
    // Before the peer's first packet, a repeated Welcome may take the next number.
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
