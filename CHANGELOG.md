# Changelog

Notable changes to vkmNetwork, newest first. Each release is tagged `vX.Y.Z`.

## 1.0.0

The first release: a UDP transport for a game. It knows nothing of what a game sends: no message types of its own past the join, no snapshots, no scene. `vkm_network` is a static library on the consumer's `glm` and `vkm_log`.

- **`Host` and `Guest`**: a host that guests join and a guest that joins one, each owning a connection's whole life: the join and its proof, numbering, acknowledgement, round trip and loss, goodbye and time-outs, on the time each `update` is handed.
- **The join token**: a guest proves its address hears what is sent to it before the host keeps anything for it, and every datagram after carries the token. It is not encryption.
- **Messages**: each arrives once and in order, either way, riding every packet until it is acknowledged. A datagram is at most 1200 bytes, and a payload past `MAX_PAYLOAD` is refused, not split.
- **Two builds refuse each other readably**: a guest names the application's protocol in its Hello, and one speaking another, or at another version of the wire, is refused.
- **`UdpSocket` and `Address`**: a non-blocking UDP socket, the same on Windows and Linux, and an IPv4 address.
- **`BitWriter` and `BitReader`**: a bit stream, least significant bit first.
- **The coders**: a float turned into the same bits on every machine (`toSigned`, `toFixed`, `fixedBits`, the smallest-three rotation coder), the library's float operations compiled with fused multiply-add and fast-math off.
- **A call outside its contract** is asserted; where asserts do not run it is refused and logged.
