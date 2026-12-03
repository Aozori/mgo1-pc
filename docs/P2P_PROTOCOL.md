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
3. **Optional compression** (session only, if peer flag `0x200` is set). The compressed form is used only if it's smaller, and then **seq bit 15 is flipped** (the counter itself runs to 65535, so the receiver compares with the sequence it expects).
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

**Receiving** (`NetPeer_ParsePacket`) reverses this: unshuffle (`P2P_Unshuffle`), verify the MAC, descramble, decompress if seq bit 15 is flipped, then process the messages. Duplicates and reordering are handled with a **32-packet sliding window** (base seq at `peer+0x2A`, bitmap at `peer+0x2C`).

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
  bit 14     (with bit 12)   this is an acknowledgement
  bit 13     long length     -> length is 2 bytes (low byte first), else 1 byte
  bit 15     msg flag 0x20   (reliable: timing request, or its answer; else: packets were lost)
length (1 or 2 bytes) · [seq u8 if reliable] · payload[length]
```

- Each peer has an outgoing queue (`peer+0x18`), an unacknowledged-reliable queue (`peer+0x1C`) and a receive queue (`peer+0x20`).
- Reliable messages are resent until acknowledged. An acknowledgement goes back as a message with the **same type and sequence and both bits 12 and 14** set; when it answers a timing request (bit 15) its one payload byte is how long the reply was held, in ms (capped at 255), which the sender subtracts from the round trip.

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

## Compression

Packets to a peer with flag `0x200` are run through **LZSS** (`Lzss_Compress` `0x001818E0` / `Lzss_Decompress` `0x00181BC8`) and the result is used only if it's smaller. Bits, most significant first, everything after the `u16 seq`:

- `1` + 8 bits: a literal byte
- `0` + 9-bit window position + 4-bit (length − 2): a copy of 2–17 bytes; position **0 ends the data**

The window is 512 bytes and writing starts at position 1. A preset dictionary is supported (`0x0023C034` / `0x0023C038`) but not used. `tools/p2p_decode.py` has both directions: the output of the game's own compressor for 349 real packets decodes exactly. In those matches the result was always 8–17% *larger*, so every packet went out plain; only bigger, repetitive ones (joining, object lists) can profit.

## Who talks to whom

**A match is a star, not a mesh.** A client has one peer: the host. It sends its own player's messages there, and the host applies them and sends them on to everyone (each receive handler re-sends when `Net_IsHost`). Packets go out on a timer, **once every 6 VBlanks (~10 a second)**.

A message's type (header bits 0-11) is a **channel**. Types from `0x40` up have bit `0x800` set on the wire.

| Channel | Use |
|---|---|
| `0x00` | handshake stream |
| `0x01` | **control**, reliable and ordered (below) |
| `0x02` | **properties** (below) |
| `0x40 + 3·player + n` | **player messages** (below): n = 0 codes `00`-`05`, 1 codes `06`-`11`, 2 codes `12`-`17` |
| `0x60` | `OnlineItemMan`: dropped items |
| `0x62` | game rules (reliable): u8 code, e.g. 6 round state, 7-10 scores and teams |
| `0x63` | `OnlineItemChara2`: the items a rule is about (Kerotan, GA-KO, ...) and their positions |
| `0x64` | `HeadUpDisplay`: u32 code 0-15 (kill messages, countdown, ...) |
| `0x66` / `0x6C` / `0x6D` / `0x6E` | `OnlineClaymoreMan`, `OnlineBookMan`, `OnlineMushRoomMan`, `OnlineStageCBoxMan` |
| `0x67` | `RadioVoiceMan` |
| `0x68`, `0x69`-`0x6B` | `VoiceChat`: control, then three voice streams (relayed, not echoed back) |
| `0x6F` | `OnlineInspectCamera` |
| `0x70` | a map's own object (one map; owner not identified) |
| `0x400`+ | objects created during the match (handed out from a counter) |

The owners' names are the actors' own name strings (`tools/overlay_names.py`). The IDs are the same on every map.

### Player messages

`u8 code`, then the fields, little-endian. A short form without the last fields means "nothing / stopped". Handlers are registered with `0x003F6550` (addresses for map `n012a`).

| Code | Fields | Meaning | Handler |
|---|---|---|---|
| `00` | 3 × f32 | **position** | `0043B840` |
| `01` | 3 × s16 | **rotation** | `0043B8B8` |
| `02` | 3 × u8, 3 × s16 position, u16 | voice line (`NetVoxManager`) | |
| `03` | u8 state (1 = respawned), u8, u16 **stamina** (30000 = full), u16 **battery** (drains with goggles on), u8, [u8] | | `003F50D8` |
| `04` | s8 attacker, s16, s16 (life and stamina changes, probably in this order), u8 cause, u8, u8 | **damage** | `00425A30` |
| `05` | u16 | **life**, from the host | `00402B40` |
| `06` | u8 flags (`10` running, `02` crouched, ...) | movement | `0043B938` |
| `07` | u8 kind, u8 killer | **dead**, until the respawn | `003E67A8` |
| `08` | u8 action, u8 flags; [3 × s16 aim point, u32 spread seed] | **weapon**: 3 raise, 4 / 5 fire, 8 lower, 10 reload, 13 pull a grenade's pin, 15 throw, 0 done | `0040DD30` |
| `09` | u8 attacker, u8 kind, u16 direction | hit reaction (probably) | `00425CA8` |
| `0A` | u8 player, u8 state, [2 × u8] | not identified | `004290F0` |
| `0B` | u8 action, [3 × s16 position, u16 heading] | not identified (an action tied to a place) | `00420F60` |
| `0C` | u8 action, u16 heading | not identified | `004244B0` |
| `0D` | u8 player, u8 action, u8, [4 × s16] | not identified | `003E9F08` |
| `0E` | u8 action, [2 × 3 × s16] | not identified | `00435238` |
| `0F` | u8 step (bit 7 a flag), s16 | not identified | `00433AC0` |
| `10` | u32 map object (0 = none), [2 × u8, 3 × s16] | using a part of the map | `004306F8` |
| `11` | u8 (two 4-bit values), 3 × s16 position, u8, u16 | not identified | |
| `12` | u8 (255 = off), [3 × s16 look direction, u32 recoil] | **first-person view** | `00440278` |
| `13` | u8 **item**, u8 **weapon**, u8 | what's in hand | `003F5360` |
| `14` | u8 sender, u16 flags, u8, 3 × s16 position, 3 × s16 direction | hit effects (blood, ...) | `00425DB8` |
| `15` | u8 (0-2, set by actor message `0x800001`), s16 **camouflage index × 10** | | `00402BC8` |
| `16` | none | one-off event | `003F52C8` |
| `17` | 3 × s16 | aim direction (every other packet) | `0043B9B8` |

Checked with `MGO_P2P_LOG` on savestates from six joined matches (~1,300 packets sent), the receive queues stored in them (messages from real hosts) and a solo match with scripted input: every player message fits its row. Codes `04`, `09`, `0B`-`0F`, `11`, `14` and `16` didn't occur; their rows come from the code alone.

### Control stream (channel 1)

`u8 code`, then the payload. Codes from `0x80` carry a counter next (`0x0028BBCB`, probably the **round number**) and are ignored when it doesn't match. `Net_CtlSend` (`0x001739D0`) sends one, `Net_CtlHandle` (`0x00173980`) registers a handler.

| Code | Direction | Meaning |
|---|---|---|
| `01` | both | leave / removed from the game |
| `02` | → host | **login**: 12 bytes, then 32 bytes name (with the game's password after it) |
| `06` | ← host | session event (handler `003DDD40`) |
| `07` | ← host | **object list**: u16 length, u8 class, u16 id, u8 operation (0 create, 1 delete, 2 end of list), data |
| `0A` | → host | asks for all properties |
| `0B` | ← host | property update (reliable) |
| `81` | → host | loaded, ready for the round (u8 own player index) |
| `82` | → host | joined the round (u8, u8: probably the team choice) |
| `83`-`86` | ← host | round state; `85` / `86` are lists of {u8 player, u8 value} |

Object classes (`0x0028BC48`, up to 32: create / read / delete functions, priority) are numbered in the order a map registers them; class 0 is the player list.

### Properties (channel 2)

Shared values the host owns: 18 tables (`0x0028D528`): 0 = the game, 1-16 = the players, 17 = the round. A table is `{u32 count, fields, data, changed bits, callbacks, flags}`, a field `{u16 offset, u16 size, u16 count, u16 flags, ...}`. The game reads and writes them with `Prop_Get` (`0x00178490`) / `Prop_Set` (`0x00178300`) `(data, offset, size, value)`; the host sends what changed as `u8 table, bitmap of fields, values`.

Player fields: `+0x02` name, `+0x14` the round's statistics (32 × u16, what the lobby's `0x4390` reports), `+0xA0` player ID, `+0xAB` connection quality 0-100.

## Not decoded yet

- The player actions marked "not identified", and the payloads of the game-rules and HUD channels.
- The exact state transitions 2/5/7, and what the host sends back in its half of the hello.

## For the port

The handshake and session constants (`0xA7130C2F`, `0x48B5ED69`, LCG multiplier `0x5D588B65`) and the algorithms above are enough to talk to PS2 players and revival hosts. Keep this layer bit-exact. Only the socket underneath (libeenet) needs replacing.
