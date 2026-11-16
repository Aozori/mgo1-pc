# P2P match protocol (UDP between players)

Decoded from `MGS3_N.ELF` (net module `0x0016C000`–`0x0017FFFF`) and checked against the `room-joined` and `in-game` savestates. Function names are in `ghidra/symbols.txt`. For how a match is joined (the lobby's `0x4321` reply → `HostJoin_ConnectToHost` → `NetPeer_Create`), see [KMSG_COMMANDS.md](KMSG_COMMANDS.md).

## Transport

- One UDP socket per game (`Net_UdpOpen`). The default local port is 11181 (`0x2BAD`); in the revival session, the host's port was 5731.
- Up to 16 peer slots (`g_NetPeers`, 0xA0 bytes each). **Slot 15 is the host's listen slot**, which accepts hellos from unknown addresses.
- Each frame, `Net_UdpSendFrame` builds and sends one packet per active peer, and `Net_UdpRecvFrame` drains the socket and matches senders by IP. A peer's port is learned from its first packet (NAT).

## Packet layout (outermost to innermost)

```
[u16 seq] [message]* [10-byte MAC]        (before obfuscation)
```

**Sending** (`NetPeer_BuildPacket`), in order:

1. Write `u16 seq` (the peer's transmit counter, `peer+0x28`, little-endian). It increments once per packet.
2. Append messages (`P2P_WriteMsg`, below).
3. **Optional compression** (session only, if peer flag `0x200` is set). The compressed form is used only if it's smaller, and then **seq bit 15 is set**.
4. **Scramble** (`P2P_Scramble`) everything after the 2-byte seq:
   - start with `k = key ^ ((seq & 0x7FFF) * 0x5D588B65 + 1)`
   - for each 4-byte little-endian word `w`: write `w ^ k`, then `k += w` (the *plaintext* word)
   - a final short word uses only its remaining bytes
5. Append a **10-byte MAC** (`P2P_Mac10`) over the scrambled packet:
   - `d = MD5(seed_le32 ‖ packet)`, then `d = MD5(seed_le32 ‖ d)`
   - `mac[i] = d[i]` for i = 0..9, then `mac[i-10] ^= d[i]` for i = 10..15
6. **Shuffle** the whole packet (`P2P_Shuffle`, length `n` including the MAC). An LCG `x` starts at `n` and steps `x = x*0x5D588B65 + 1`:
   - for bytes 0 and 1: `b[i] ^= b[2 + (x>>16) % (n-2)]`
   - then twice: swap `b[i]` with `b[(x>>16) % n]` for i = 0, 1

**Receiving** (`NetPeer_ParsePacket`) reverses this: unshuffle (`P2P_Unshuffle`), verify the MAC, descramble, decompress if seq bit 15 is set, then process the messages. Duplicates and reordering are handled with a **32-packet sliding window** (base seq at `peer+0x2A`, bitmap at `peer+0x2C`).

### Keys

| Phase | Scramble key | MAC seed |
|---|---|---|
| Handshake (peer state < 8) | `0xA7130C2F` (fixed) | `0x48B5ED69` (fixed) |
| Session (state 8) | `r_local ^ r_remote` | `r_local ^ r_remote ^ 0x48B5ED69` |

- `r_local` (`peer+0xC`) is generated when the peer is created: `remote IP + RCNT2 + RCNT3*65536`, i.e. seeded from the PS2 hardware timer counters.
- `r_remote` arrives in the other side's hello. `NetPeer_SetRemoteRandom` stores `peer+4 = r_remote` and `peer+8 = r_remote ^ 0x48B5ED69`. The code computes the key as `peer+4 ^ peer+0xC` and the seed as `peer+8 ^ peer+0xC`.
- While still in the handshake, a receiver also accepts the session seed. When it matches, it sets peer flag bit 0 ("remote switched to session keys") and descrambles with the session key.
- Snapshot check (`room-joined`, slot 0, state 8): `peer+8 == peer+4 ^ 0x48B5ED69` ✓, and `peer+0xC ≠ peer+4` ✓.

## Message framing (`P2P_WriteMsg`)

```
u16 hdr  (little-endian)
  bits 0-11  message type
  bit 12     reliable        -> a 1-byte sequence number follows the length
  bit 14     (with bit 12)   second delivery flag (msg flag 2; ordered?)
  bit 13     long length     -> length is 2 bytes (low byte first), else 1 byte
  bit 15     msg flag 0x20   (set while a reliable message awaits its ack)
length (1 or 2 bytes) · [seq u8 if reliable] · payload[length]
```

- Each peer has an outgoing queue (`peer+0x18`), an unacknowledged-reliable queue (`peer+0x1C`) and a receive queue (`peer+0x20`).
- Reliable messages are resent until acknowledged. An acknowledgement goes back as a small **type `0xD`** record carrying the original header, sequence and **round-trip time in ms (capped at 255)**.
- The per-message types (game state, player input, chat…) aren't decoded yet.

## Handshake and peer states

| State | Meaning |
|---|---|
| 0 | free slot |
| 3 | **listening** (kind 2, host slot 15). ✓ `in-game` (hosting, nobody joined): slot 15 is in state 3 with zero keys |
| 4 | **connecting to a host** (kind 4, created by `HostJoin_ConnectToHost`) |
| 2, 5, 7 | intermediate handshake states (via `NetPeer_HandshakeStep`) |
| 6 | handshake failed / closed |
| 8 | **established**. ✓ `room-joined`: slot 0 in state 8, flags `0x0207`, tx seq 27, rx base 181 |

1. The joiner creates its peer (kind 4 → state 4) and opens a reliable **handshake stream** (`peer+0x30`).
2. It sends its **hello** (`NetPeer_SendHello`): **`u32 r_local` · `u8 flags` · `u32 player ID`**. The flag byte comes from HostJoin: `2` = compression allowed (→ peer flag `0x200`); `3` = compression + LAN (`0x100` | `0x200`).
3. The host's slot 15 receives it (handshake keys), reads it with `NetPeer_ReadHello` (`u32 r_remote`, `u8 flags`, up to 16 more bytes), creates a real peer slot with `NetPeer_Create`, sets `r_remote`, and calls `g_NetOnNewPeer`.
4. Both sides exchange their random values, switch to session keys (flag bit 0) and finish the handshake (flag bit 1) → **state 8**.

Peer flags seen: `0x0001` remote uses session keys · `0x0002` handshake stream done · `0x0004` port learned · `0x0100` LAN · `0x0200` compression · `0x0400` (special hello mode: hello reduced to 1 byte).

## Not decoded yet

- `P2P_Compress_maybe`: the compression algorithm.
- The individual message types inside session packets (player state, shots, chat, scores).
- The exact state transitions 2/5/7, and what the host sends back in its half of the hello.

## For the port

The handshake and session constants (`0xA7130C2F`, `0x48B5ED69`, LCG multiplier `0x5D588B65`) and the algorithms above are enough to talk to PS2 players and revival hosts. Keep this layer bit-exact. Only the socket underneath (libeenet) needs replacing.
