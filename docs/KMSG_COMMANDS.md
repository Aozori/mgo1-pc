# KMsg command table (MGO server protocol)

Extracted from `MGS3_N.ELF` and the lobby RAM snapshot. Function names below are in `ghidra/symbols.txt`; for the wire format see [NOTES.md](NOTES.md) (Channel 2).

## How it works

- **Requests** are built by `KMsg_SetCommand(msg, cmd)` inside one function per request (`KMsg_Req_XXXX`). They're found by recovering the constant in `a1` at all 43 call sites (`tools/call_args.py`).
- **Request IDs:** most request functions end with a tail jump to **`KMsg_ReqDone(ctx, reqid)`**. It checks a per-request state table (`ctx+0x1108`, IDs `0x00`–`0x28`) and returns true once the reply has arrived (state 2). The game calls the request function every frame: the first call sends, later calls poll.
- **Replies** go through three per-connection dispatchers called from `KMsg_PollConnections`. Each one switches on the received command and calls `KMsg_On_S<slot>_XXXX`.
- **Convention:** a reply is usually **request + 1** (odd). Received even commands (`0x3044`, `0x4104`, `0x4212`, `0x4302`, `0x4502`, `0x4512`, `0x4582`, `0x4602`) are probably unsolicited server messages, or extra parts of a reply.
- **Encryption:** only some payloads use **Blowfish** (`KMsg_BlowfishPayload`, 8-byte blocks, two big-endian u32 halves; standard π tables at `0x0026FDE8`). The XOR + MD5 header steps apply to every message. The revival pnach `disable-crypto` turns `KMsg_BlowfishPayload` into an immediate return, so **revival servers expect unencrypted payloads**.

## Slot 0: gateway (`mgs3sgate02.konamionline.com:5731`, connected during `NewOLMAccount`)

| Request | Req ID | Function | Reply / received | Handler |
|---|---|---|---|---|
| Request | Req ID | Function | Reply / received | Handler |
|---|---|---|---|---|
| `0x2005` **get server list** | `0x0A` | `0x001918B8` | `0x2002` begin → `0x2003`… records → `0x2004` end | `0x00191178` / `0x00191200` / `0x00191388` |
| `0x2006` | `0x0B` | `0x00191A08` | `0x2007` | `0x00191408` |
| `0x2008` **get news** | `0x0C` | `0x00191AD8` | `0x2009` result → `0x200A`… records → `0x200B` end | `0x001914A0` / `0x00191580` / `0x00191700` |

### Gateway payload layouts (decoded, and checked against the lobby snapshot)

All fields are big-endian. "str[n]" = exactly n bytes on the wire (`KMsg_GetFixedStr`), NUL-padded. "cstr" = NUL-terminated (`KMsg_GetCStr`).

| Command | Direction | Payload |
|---|---|---|
| `0x2005` | → | *(empty)* |
| `0x2002` | ← | *(empty)*. Starts the list: `ctx+0x1370` = 1, count `ctx+0x1374` = 0 |
| `0x2003` | ← | one or more **server records** until the payload ends (see below). Stored at `ctx+0x1378 + i*0x30`, max 200 |
| `0x2004` | ← | *(empty)*. Ends the list, request `0x0A` → done |
| `0x2006` | → | *(empty)* |
| `0x2007` | ← | `u32` value, stored sign-extended at `ctx+0x38F8` (meaning unknown; −1 in the snapshot). Request `0x0B` → done |
| `0x2008` | → | `u8` (the request function's 2nd argument; probably a language or news category) |
| `0x2009` | ← | `u32 result`. 0 starts the news list (`ctx+0x3900` = 1, count `ctx+0x3904` = 0). Non-zero: request `0x0C` done with that result |
| `0x200A` | ← | one or more **news records** until the payload ends. Stored at `ctx+0x3908 + i*0x25C`, max 10 |
| `0x200B` | ← | `u32 result`. Ends the news list, request `0x0C` done with that result |

**Server record** (`0x2003`), 46 bytes on the wire, stored in a 0x30-byte entry:

| Wire order | Type | Entry offset | Meaning (snapshot values) |
|---|---|---|---|
| 1 | `u32` | `+0x00` | server ID (1, 2, 3, 4) |
| 2 | `u32` | `+0x04` | **type: 0 = gate, 1 = account server, 2 = lobby server** |
| 3 | `str[16]` | `+0x08` | name (`gate-server`, `account-server`, `SNAKE`, `DEV`) |
| 4 | `str[15]` | `+0x19` | IPv4 address as dotted text |
| 5 | `u16` | `+0x2A` | TCP port (5731, 5732) |
| 6 | `u16` | `+0x2C` | **current players** (SNAKE = 4, DEV = 0, as shown on the lobby screen) |
| 7 | `u16` | `+0x2E` | display order? (1–4) |

`KMsg_ConnectAccountServer` / `KMsg_ConnectLobbyServer` (`KMsg_ConnectListed` kind 1 / 2) connect to an entry of that type, using its `+0x19` host and `+0x2A` port.

**News record** (`0x200A`), stored in a 0x25C-byte entry:

| Wire order | Type | Entry offset | Meaning (snapshot) |
|---|---|---|---|
| 1 | `u32` | `+0x00` | news ID (9) |
| 2 | `u8` | `+0x04` | category/flag? (0) |
| 3 | `str[19]` | `+0x06` | date `YYYY-MM-DD HH:MM:SS` (`2026-04-23 07:04:39`) |
| 4 | `str[64]` | `+0x1A` | title (`"Where is everyone?"`) |
| 5 | `cstr` | `+0x5B` | body, up to about 512 bytes (149 in the snapshot) |

### Request bookkeeping

- `KMsg_SetReqState(ctx, id, s)`: `ctx+0x1108 + id*4`; 0 idle, 1 pending (set after sending), 2 done (set by the reply handler).
- `KMsg_SetReqResult(ctx, id, code)`: `ctx+0x11AC + id*4`. It reads −128 until a result arrives.
- `KMsg_ReqDone(ctx, id)`: true once the state is 2, which also resets it.
- Request IDs `0x00` (`0x0003`/`0x0004`) and `0x07`–`0x09` (disconnect per slot) are shared by all slots.
- In the lobby snapshot, the KMsg context was at `0x00E60EA0` (heap; it moves between sessions).

## Slot 1: account server (server-list type 1)

| Request | Req ID | Function | Reply / received | Handler |
|---|---|---|---|---|
| `0x3001` **hello** | `0x01`+slot | `0x00190C00` | `0x3002` **challenge** | `0x00191DF0` → `KMsg_OnCtl_3002_Challenge` |
| `0x3003` 🔒 **account login** | `0x05` | `0x00191E08` | `0x3004` **login result + session token** | `0x00192040` |
| `0x3040` **get player info** | `0x0D` | `0x001926E0` | `0x3041` | `0x00192138` |
| `0x3042` **get messages** | `0x0E` | `0x00192800` | `0x3043` result → `0x3044`… records → `0x3045` end | `0x00192228` / `0x00192308` / `0x00192498` |
| `0x3046` | `0x0F` | `0x00192990` | `0x3047` | `0x00192548` |

### Login (decoded, and checked against the lobby snapshot)

The sequence: connect to the account server → **`0x3001` hello → `0x3002` challenge → `0x3003` login → `0x3004` result + token** → `0x3040` player info (and `0x3042` messages). Then connect to the chosen lobby server and send `0x3001` → `0x3002` → **`0x3003` lobby login with the token** → `0x3004`.

| Command | Dir | Payload (big-endian) |
|---|---|---|
| `0x3001` | → | *(empty)*. Sent on any slot (`KMsg_Req_3001_Hello(ctx, slot)`) |
| `0x3002` | ← | `str[16]` **challenge**, stored per slot at `ctx+0x10C6 + slot*0x10` |
| `0x3003` (account, slot 1) 🔒 | → | `str[16]` **username** · `bytes[16]` **`MD5(username ‖ challenge ‖ password)`** |
| `0x3004` (account) | ← | `u32 result`; if 0: `bytes[16]` **session token** → `ctx+0x10F6` |
| `0x3003` (lobby, slot 2) 🔒 | → | `u32` **player ID** (from `0x3041`) · `bytes[16]` **session token** (the lobby challenge isn't used) |
| `0x3004` (lobby) | ← | `u32 result` |
| `0x3040` | → | *(empty)* |
| `0x3041` | ← | `u32 result`; if 0: `u32` **player ID** · `str[16]` **persona name** → `ctx+0x6840` |
| `0x3042` | → | `u8` (category?) |
| `0x3043` | ← | `u32 result`. 0 starts the list (`ctx+0x50A0` = 1, count `ctx+0x50A4` = 0) |
| `0x3044` | ← | records until the payload ends, stored at `ctx+0x50A8 + i*0x25C`, max 10: `u32` ID · `u8` · `u8` · `str[19]` date · `str[64]` title · `cstr` body (the news format plus one extra byte) |
| `0x3045` | ← | `u32 result`. Ends the list |
| `0x3046` | → | `u32` (an ID; perhaps "mark message read"; unconfirmed) |
| `0x3047` | ← | `u32 result` |

Login details:
- **The MD5 input is the raw concatenation** `username ‖ challenge(16 raw bytes) ‖ password`, built with `"%s"` (no separators or terminators). Length = `len(user) + 16 + len(pass)`.
- Username and password are **at most 16 characters**, and `KMsg_IsValidName` rejects bytes `0x01`–`0x1F` and `0x80`–`0x9F`. They're stored at `ctx+0x10A4` and `ctx+0x10B5`. **The game keeps the password in plaintext in RAM**; avoid copying that in the port.
- On the wire, the password itself is never sent, only the salted MD5. On original servers, the payload was also **Blowfish-encrypted with a static 56-byte key** (`g_KMsgBlowfishKey`, `0x0026FDB0`). The key is set once when the context is created (`Net_CreateKMsgCtx` → `KMsg_InitCipher` → `BF_SetKey` into `ctx+4`); it isn't per session. The revival pnach disables the encryption.
- Snapshot check: the account login completed with result 0; the token is present; all challenges are wiped after use; player ID and persona name are filled in; `0x3042` returned an empty list; the lobby login is still pending (the lobby hasn't been picked yet).
- The KMsg context is reachable at any time through **`g_KMsgCtx` (`0x0028C580`)**.

## Slot 2: lobby server (server-list type 2, e.g. `SNAKE`, `DEV`)

| Request | Req ID | Function | Reply / received | Handler |
|---|---|---|---|---|
| `0x3003` 🔒 **lobby login** (player ID + token, see Login) | `0x06` | `0x00197708` | `0x3004` (and `0x3002` challenge) | `0x00192F90` (`0x00192F78`) |
| `0x4100` | `0x10` | `0x00197840` | `0x4101` | `0x00193040` |
| `0x4102` | `0x11` | `0x001978F8` | `0x4103` | `0x00193818` |
| | | | `0x4104` | `0x001932C0` |
| | | | `0x4105` | `0x00193AC0` |
| `0x4110` | `0x12` | `0x001979E0` | `0x4111` | `0x00194048` |
| `0x4112` | `0x13` | `0x00197AD8` | `0x4113` | `0x001940E8` |
| `0x4210` | `0x14` | `0x00197BD0` | `0x4211` | `0x00194188` |
| | | | `0x4212` | `0x00194268` |
| | | | `0x4213` | `0x001943A0` |
| `0x4300` | `0x15` | `0x00197D38` | `0x4301` | `0x00194450` |
| | | | `0x4302` | `0x00194530` |
| | | | `0x4303` | `0x00194778` |
| `0x4304` | `0x16` | `0x00197EA8` | `0x4305` 🔒 | `0x00194838` |
| `0x4310` 🔒 | — | `0x00194C40` | `0x4311` | `0x00194FE0` |
| `0x4312` | `0x18` | `0x00197FA8` | `0x4313` | `0x00195080` |
| `0x4316` | `0x19` | `0x00198090` | `0x4317` | `0x00195610` |
| `0x4320` 🔒 | — | `0x001956B0` | `0x4321` | `0x001957F8` |
| `0x4322` | `0x1B` | `0x001981E0` | `0x4323` | `0x00195910` |
| `0x4340` | — | `0x001959B0` | `0x4341` | `0x00195AB0` |
| `0x4342` | — | `0x00195BA0` | `0x4343` | `0x00195CA0` |
| `0x4344` | — | `0x00195D90` | `0x4345` | `0x00195EA0` |
| `0x4346` | — | `0x00195F90` | `0x4347` | `0x00196090` |
| `0x4380` | `0x1C` | `0x001984D0` | `0x4381` | `0x00196180` |
| `0x4390` | — | `0x00196220` | `0x4391` | `0x00196448` |
| `0x4392` | `0x1E` | `0x001985D0` | `0x4393` | `0x001964E8` |
| `0x4394` | — | `0x00196588` | `0x4395` | `0x001967F8` |
| `0x4398` | `0x20` | `0x001986F8` | `0x4399` | `0x00196898` |
| `0x4500` (×3) | `0x21`, `0x22`, — | `0x00198A88`, `0x00198CA8`, `0x00198838` | `0x4502`? | `0x00196938` |
| `0x4510` (×3) | `0x23`, `0x24`, — | `0x00198B98`, `0x00198DC0`, `0x00198960` | `0x4512`? | `0x00196B98` |
| `0x4580` | — | `0x00198ED8` | `0x4581` / `0x4582` / `0x4583` | `0x00196E00` / `0x00196F38` / `0x001970D8` |
| `0x4600` | `0x27` | `0x00199604` | `0x4601` / `0x4602` / `0x4603` | `0x00197268` / `0x00197350` / `0x001974E0` |
| `0x4700` | `0x28` | `0x00199820` | `0x4701` | `0x001975A0` |

`Lobby_Update_maybe` directly calls the `0x4500`/`0x4510` variants and `0x4398`.

### Lobby payload layouts

Extracted with `tools/kmsg_layout.py` from the decompiled builders and handlers. All fields are big-endian. Requests list what's sent; replies list the fields after the leading `u32 result` unless noted. **Meanings marked ✓ are confirmed by the `lobby-menu`/`in-game` snapshots; the rest are inferred from layout.**

| Cmd | Dir | Payload | Meaning |
|---|---|---|---|
| `0x4100` → `0x4101` | ↔ | → *(empty)* · ← `u32` · `str[16]` · `u32` · `str[16]` · `u16`×4 · `u32`×3 · `str[320]` · `str[32]` · `u32`×4 | own profile |
| `0x4104` | ← | `u32`×3 · `u16`×2 · ~27×`u32` (completes request `0x10`) | own stats |
| `0x4102` → `0x4103`/`0x4105` | ↔ | → `u32` player ID · ← same shapes as `0x4101`/`0x4104` → `ctx+0x7208` | another player's profile and stats |
| `0x4110` / `0x4112` | → | `bytes[320]` / `bytes[32]` → `u32 result` | upload profile blocks (the 320/32-byte fields of `0x4101`) |
| `0x4210` → `0x4211`, `0x4212`…, `0x4213` | ↔ | ← records `u32` · `str[16]` · `u32` → `ctx+0x78F4` | a player list (friends?) |
| `0x4300` → `0x4301`, `0x4302`…, `0x4303` | ↔ | ← records (see "Game list entry") → 0x34-byte entries at `ctx+0xE914` (count `ctx+0xE910`) | **game list** (Join Game) ✓ (`join-menu`: 2 rooms, rule/map/player counts match the screen) |
| `0x4304` → `0x4305` 🔒 | ↔ | ← `str[16]` name · `str[128]` comment · `u8` **has-password** · `str[16]` **password** · `u8` · 16×(`u8`,`u8`) rotation · 4×`u8` · `u32` · `u16` · `u32` · … → `ctx+0x6F50` (0x2B4 bytes) | **my game's details** ✓ (name `huh?`, comment 14 chars, flag 1, password 4 chars, rotation `(0,5)`, then `2,1,0,8`) |
| `0x4310` 🔒 → `0x4311` | ↔ | → `bytes[16]` name · `bytes[128]` comment · `u8` · `bytes[16]` password · `u8` · 6×`u8` · `u32` · `u16` · `u32` · `u16` · `u8` · 9×`u32` | **create game** ✓ (request `0x17` completed in-game) |
| `0x4312` → `0x4313` | ↔ | → `u32` game ID · ← `u32` · `str[16]` · `str[128]` · `u8` · `u8` · 7×`u8` · … (no password) → `ctx+0xE658`; includes the **player records** and the **rule/map rotation** (`+0x234` rules, `+0x244` maps) | **game details by ID** ✓ (Host Info screen: 12-entry rotation; Player List screen: 3 players) |
| `0x4316` → `0x4317` | ↔ | → *(empty)* | completed after creating the room (start/ready?) |
| `0x4320` 🔒 → `0x4321` | ↔ | → `u32` game ID · `bytes[16]` password · ← `str[16]` **host WAN IP** · `u16` **WAN port** · `str[16]` **host LAN IP** · `u16` **LAN port** → `ctx+0x6F28`/`+0x6F3A`/`+0x6F3C`/`+0x6F4E` | **join game** ✓ (`room-joined`: result 0, port 5731, peer slot 0 = that address) |
| `0x4322` → `0x4323` | ↔ | → *(empty)* | leave game? |
| `0x4340`/`42`/`44`/`46` → `+1` | ↔ | → `u32` (`0x4344` adds `u8`) · ← `u32` · `u32` | list add/remove operations (friends/blacklist?) |
| `0x4380` → `0x4381` | ↔ | → *(empty)* | ? |
| `0x4390`, `0x4394` | → | long runs of `u8`/`u16`/`u32` (settings-shaped) | host settings updates? |
| `0x4392(u8)`, `0x4398(u32×3)` | → | → `u32 result` | `0x4398` completed after creating the room |
| `0x4500`/`0x4510` `(u8 idx, u32)` → `0x4502`/`0x4512` | ↔ | ← `u32` · `u8` · `str[16]` / `u8` · `u32`; request ID = `0x21`/`0x23` + idx | indexed per-player queries (from `Lobby_Update_maybe`) |
| `0x4580(u8 idx)` → `0x4581`, `0x4582`…, `0x4583` | ↔ | ← records `u32` · `str[16]` · `u16` · `str[16]` · `u32` · `str[16]` → `ctx+0x1CED0`/`0x1D760` | player/lobby/game location list? |
| `0x4600(u8, u8, bytes[16])` → `0x4601`, `0x4602`…, `0x4603` | ↔ | ← same record shape → 0x44-byte entries at `ctx+0x1B43C` | **player search by name**? (player · lobby · game) |
| `0x4700` → `0x4701` | ↔ | → `u16` · `str[16]` (validated like a name) · `u16` · `u16` | sent on entering the lobby ✓ (request `0x28` completed in `lobby-menu`); maybe an address report |

Snapshot sequence: entering the lobby completes the lobby login (request 6), news (`0x0C`) and `0x4700` (`0x28`). Creating the room adds `0x4310` create (`0x17`), `0x4304` my details (`0x16`), `0x4316` (`0x19`) and `0x4398` (`0x20`). The game list was never fetched (Join Game wasn't opened), so `ctx+0xE910` = 0.

**Note:** the server returns the room password to the host inside the encrypted `0x4305`, and keeps it in RAM in plaintext (`ctx+0x6F50+0x97`).

### Rule and map IDs (from the Host Info screen vs. the `0x4313` rotation)

| Rule ID | Rule | | Map ID | Map |
|---|---|---|---|---|
| 0 | Deathmatch | | 1 | Lost Forest |
| 1 | Team Deathmatch | | 2 | Ghost Factory |
| 2 | *(not seen)* | | 3 | City Under Siege |
| 3 | Capture Mission | | 4 | Killhouse A |
| 4 | Sneaking Mission | | 5 | Killhouse B |
| | | | 6 | Killhouse C |
| | | | 7 | Svyatogornyj East |
| | | | 8 | Mountaintop |
| | | | 9 | Graniny Gorki Lab |
| | | | 10 | Pillbox Purgatory |
| | | | 11 | High Ice |
| | | | 12 | Brown Town |

### Game list entry (`0x4302`, 0x34 bytes at `ctx+0xE914`)

Wire order equals struct order: `u32` · `str[16]` · `u8` · `u8` · `u8` · `u8` · `u8` · `u8` · `str[2]` · `u8` · `u32` · `u8` · `u8` · `u32` · `u16` · `u32`.

| Offset | Type | Meaning (`join-menu` values) |
|---|---|---|
| `+0x00` | `u32` | game ID (13867, 13976) |
| `+0x04` | `str[16]` | host/room name (`Ants Go Forever`, `SaveMGO Host`) |
| `+0x15` / `+0x16` | `u8` | ? (0 / 1 in both) |
| `+0x17` | `u8` | **rule ID** (3 = CAP, 1 = TDM) ✓ |
| `+0x18` | `u8` | **map ID** (6 = Killhouse C, 11 = High Ice) ✓ |
| `+0x19` | `u8` | ? (0) |
| `+0x1A` | `u8` | **max players + 1** (17 → "/16", 9 → "/08") ✓ |
| `+0x1B` | `str[2]` | ? (`H\x02`, `A\x02`); the 2nd room's `0x4313` details carry `A\x02` too |
| `+0x1D` | `u8` | **current players + 1** (1 → "00", 4 → "03") ✓ (the host isn't counted on screen) |
| `+0x20` | `u32` | ? (100) |
| `+0x24` / `+0x25` | `u8` | ? (0) |
| `+0x28` | `u32` | ? (100, 1000) |
| `+0x2C` / `+0x30` | `u16` / `u32` | ? (0) |

### Player record (inside the `0x4313` game details, 0x2C bytes each)

`u32` **play time in seconds** (132,298 → the Player List's "2204" minutes ✓) · `u32` (100) · `u32` player ID (6296 for all three `HOST_BOT1` bots) · `str[16]` name · `u8` (`0xFE`) · … (score/kill/death were all 0 on screen). A raw copy of the last received message (wire order, big-endian) sits in the slot-2 receive buffer around `ctx+0x1EA48`.

### Join → P2P hand-off (HostJoin screen, menu module)

1. `HostJoin_SendJoin` (`0x0036DBA0`): `KMsg_Req_4320_JoinGame(ctx, gameId, password)`, then poll `KMsg_JoinGame_Done` / `KMsg_JoinGame_Result`.
2. `HostJoin_ConnectToHost` (`0x0036D9F0`):
   - **If the host's WAN IP equals our own public IP** (`cfg+0x288`, learned by STUN), use the **LAN** address/port, with a 1,500 ms timeout and LAN flag set. Otherwise use the **WAN** address/port, with a 4,500 ms timeout.
   - `inet_aton` the address, then **`NetPeer_Create(ip, port, state 4, hello, 5)`** with **hello = `u8` 2 (WAN) or 3 (LAN) · `u32` our player ID** (`ctx+0x6840`).
3. From here, match traffic is the P2P UDP channel (`Net_Udp*`, NOTES.md Channel 1). In `room-joined`, peer slot 0 is in state 8 with the host's address and port 5731.

The menu module (including HostJoin) is **unloaded during a match**: its code region is overwritten by match code, while its string data remains. That's why `room-joined` has no callers of the join functions.

## All slots: connection control

| Command | Direction | Where |
|---|---|---|
| `0x0003` | sent | `0x0018F6F0`, `0x0018F998`, `0x0018FAF0` (three generic senders) |
| `0x0004` | received | each slot's dispatcher → `KMsg_OnCtl_0004`: payload `u32 result`, completes request ID `0x00`. Probably the reply to `0x0003` |
| `0x0005` | sent and received | sent by `0x00190E00` (reached from `Lobby_Update_maybe`); handled by `KMsg_OnCtl_0005`: **empty payload**, completes request ID `0x07`+slot. **Disconnect / disconnect ack** |

🔒 = payload is Blowfish-encrypted in the original game (both directions are listed where seen).

## Unknown or next

- **Meanings.** The screens trigger requests through actor callbacks (function pointers), so call-graph tracing doesn't reach them. Next: decompile the request builders (`KMsg_Put*` sequences give the payload layouts) and the reply handlers (where results are stored, and which screen reads them).
- Request IDs `0x17`, `0x1A`, `0x1D`, `0x1F`, `0x25` and `0x26` are polled by functions that don't build a message themselves (second-stage polls, or requests built another way).
- ~~The Blowfish key~~: a static 56-byte key in the executable (see Login).
- ~~`0x3003`~~: account login and lobby login (see Login). `0x4310`/`0x4320` are encrypted too; game passwords, perhaps.
