# Reverse-engineering notes

Source disc: *Metal Gear Solid 3 – Subsistence (USA) (En,Es) (Disc 2) (Persistence)*, 2,999,189,504 bytes.

## Disc layout (Disc 2)

- `SYSTEM.CNF` boots `cdrom0:\SLUS_212.43;1` (VER 1.00, NTSC).
- `SLUS_212.43` (356 KB packed): the Persistence menu/loader. It references `cdrom0:\MGS\NET\MGS3_N.ELF;1`, so it chain-loads the online executable.
- `MGS/NET/`: **the Metal Gear Online executable and data**
  - `MGS3_N.ELF` (570 KB packed, 1,542,688 bytes unpacked)
  - `STAGE_N.DAT` (155 MB), `SLOT_N.DAT` (161 MB): online-specific archives
- `MGS/`: shared archives (`BGM_2`, `VOX_2`, `CODEC_2`, `DEMO_2`, `MOVIE_2`, `SLOT`, `STAGE_2`). MGO probably also reads some of these (strings reference `%s` under `cdrom0:\MGS\`).
- `MODULES/`: IOP modules. `DEV9.IRX` + `SMAP.IRX` (network adapter), `DNAS300.IMG` (DNAS auth), `IOPRP300.IMG` (IOP replacement image), `MODULE.IPK` / `MODNCD.IPK` (packed module bundles, format TBD), `PLD.IRX`.
- `NTCNF/`: Sony's network configuration utility (`MAIN.ELF`). This is not game code, so ignore it.
- `LICENSE/LIBEENET.TXT`: the game uses Sony's **libeenet** EE-side TCP/IP stack.

## Executable packing

Both `SLUS_212.43` and `MGS3_N.ELF`:
- Are stripped: no `.symtab`, and `.mdebug.eabi64` is empty. The `eabi64` naming points to an EE GCC toolchain.
- Have one PT_LOAD at `0x00800000`. `.text` = `u32 uncompressed_size` + **zlib stream** + two pointer words + an ~12 KB unpacker stub (zlib's inflate plus a driver). The ELF entry point is inside the stub.

### Unpacker stub (identical code in both files; only the addresses differ)

Disassembled from the MGS3_N entry `0x00886D58`:

1. `sp = 0x01D00000`, then call the driver.
2. Build a `z_stream` on the stack: `next_in = 0x00800004`, `avail_in = stream length`, `next_out = *(u32*)0x00885BF4`, `avail_out = 0x10000000`. The zalloc heap is at `0x00A00000`.
3. Loop `inflate(strm, Z_NO_FLUSH)` until `Z_STREAM_END` or the input runs out, then call `inflateEnd`.
4. **Anti-tamper:** add up all u32 words of the stub (`0x00886D50`–`0x00889D78`) and **XOR the sum into word 1 of the unpacked image.** Patching the stub therefore corrupts that word.
5. Call `*(u32*)0x00885BF8`, the real entry point.

| | MGS3_N.ELF | SLUS_212.43 |
|---|---|---|
| Unpacked size | 1,542,688 | 1,081,044 |
| **Load address** | **`0x00100000`** | **`0x00100000`** |
| **Real entry** | **`0x00100024`** | **`0x00100024`** |
| Checksum range | `0x00886D50`–`0x00889D78` | `0x00852A60`–`0x00855A88` |
| Checksum | `0x25CBF968` | `0x259FD249` |

`tools/unpack_elf.py` reads all of these from the stub's own instructions (and checks the patterns), applies the XOR fix, and with `--elf` writes a minimal ELF at the right address for Ghidra (`disc/*.unpacked.elf`).

**Verified:** the code at `0x00100024` is the standard EE startup routine. It zeroes every GPR with `padduw`, then HI/LO, HI1/LO1, SA (`mtsah`) and the FPRs. `tools/mipsdis.py` doesn't decode MMI ops, so it shows them as `.word`.

The unpacked image starts with an 8-byte header before the code: word 0 is `0x438EF160` (MGS3_N) or `0x438EF15D` (SLUS), and word 1 after the XOR fix is `0x1E8FA73B` or `0x1E8FA734`. The two files' values are almost identical, so this is probably a build ID or timestamp. Zeros follow up to the entry point.

### Open questions
- [x] ~~Load address of the unpacked image~~: `0x00100000`, entry `0x00100024`.
- [x] ~~What the 8-byte image header means~~: word 0 is a **Unix build timestamp**. MGS3_N `0x438EF160` = 2005-12-01 12:49:36 UTC; SLUS `0x438EF15D` = 3 s earlier. `STAGE_N.DAT` (`0x438EF924`, 13:22:44) and `SLOT_N.DAT` (`0x438E1483`, 2005-11-30 21:07:15) start the same way. Word 1 is unknown (it gets the unpacker's checksum XOR).
- [x] ~~Find the `.bss` range and `_gp` value~~: see "Startup code" below.

### Startup code (MGS3_N, Sony's standard EE startup routine, read by hand from `0x00100024`)

| Item | Value | Source |
|---|---|---|
| **`_gp`** | **`0x002809F0`** | `a0` of `SetupThread` (syscall `0x3C`), copied to `gp` |
| `.bss` | `0x00278A80`–`0x002D6650` | zero-fill loop at `0x00100138` |
| Stack | top `0x01FFF000`, size `0xFF0` requested | `SetupThread` a1/a2 |
| `argc`/`argv` block | `0x0027CB40` | `SetupThread` a3 |
| Thread exit handler | `0x00100270` | `SetupThread` t0 |
| Heap | start `0x002D6650` (bss end), arg `0x4000` | `SetupHeap` (syscall `0x3D`) |
| SDK init | `0x001FEA10` (probably `_InitSys`), then `0x001F5920(0)` (`FlushCache`) | |
| Constructors | `0x00201B08` (`_init`), `0x001ED620(0x00201B2C)` (probably atexit registration) | |
| **`main(argc, argv)`** | **`0x00100608`** | `jal` at `0x00100254` |
| `exit` | `0x001ED708` | tail jump at `0x0010025C` |

In Ghidra, set `gp = 0x002809F0` across the whole image before auto-analysis, and add a zero-filled `.bss` block at `0x00278A80`, size `0x5DBD0`.
- [ ] `.DAT` archive format (STAGE/SLOT/etc.) and the `.IPK` module packages.

## Strings of interest (MGS3_N unpacked)

- Network: PPPoE handling (`pppoe: unknown version/type packet`), `ipversion: %d`, a `version 1.1.33` string (probably the net library version), and the DNAS module path.
- `libdbc.a` / `dbcman.irx` version check (Sony's controller/device library).
- `host0:./%s` and `host0:./modules/%s`: leftover development paths for loading from a devkit host. Useful later: the runtime can map `host0:` to a local folder.
- About 990 strings of 6 or more characters in total, compared with 298 in the loader.

## Ghidra project (first pass)

Run `ghidra\analyze.cmd` to re-import from scratch. It sets up memory and `gp`, applies `ghidra/symbols.txt` and writes the string report. Use `ghidra\run_script.cmd ApplySymbols.java` after editing names, and `ghidra\decompile.cmd <addr>...` to dump C to `ghidra/out/decomp/`.

Auto-analysis takes about 28 seconds. It finds **3,794 functions** and 2,610 strings (849 referenced from code).

### Code layout

| Range | Contents |
|---|---|
| `0x00100000`–`0x0017FFFF` | **Game code.** MGS-engine naming: `GM_` (game), `GV_` (core/actors/memory), `New…` actor constructors, source names `dmapack.c`, `bound.c`. |
| `0x00180000`–`0x0020FFFF` | **Sony SDK:** DMA debug, kernel/libc, **libeenet** (BSD-derived TCP/IP, DHCP, PPPoE, routing, SMAP Ethernet driver), libdbc, TLB setup. A port replaces this layer; don't reverse it. |

The naming matches the MGS1 PSX decompilation community's conventions (`GV_`, `GM_`, `DG_`, actor `act`/`die` callbacks), so their structure is a useful guide.

### Boot flow

`main` (`0x00100608`) starts **`GameThread` (`0x00100498`)** and then only waits for a power-off request.

`GameThread` runs:
1. SDK init
2. `Dnas_RebootIop` (`0x00100688`): reboots the IOP with `DNAS300.IMG`, so DNAS is a whole IOP environment
3. `Net_LoadModules_Cdrom(0xF00000)` (`0x001007B0`): `DEV9.IRX`, then `MODNCD.IPK` loaded by `PLD.IRX`
4. Timer setup (`RCNT1`)
5. **`g_FileNameVariant = 2`** (MGO selects the `net/*_n.dat` archive names)
6. About 15 subsystem inits
7. **`GV_FrameTick_maybe` (`0x00122768`) in a loop**: the per-frame engine tick

### File system (key to the port)

`FileTable_OpenAll` (`0x00100950`) walks `g_FileTable` (`0x00229B10`). Each entry is 24 bytes: `name[4]` (variants such as `stage.dat` / `stage_2.dat` / `net/stage_n.dat` / `stage_3.dat`), `fd`, `u8 device`, `u8 disc`.

The device byte picks the source:

| Device | Path format | Meaning |
|---|---|---|
| 0 | `cdrom0:\MGS\%s;1` (uppercased; the disc digit is patched in) | DVD |
| 1 | `pfs0:/mgs/%s` | **PS2 hard drive install** |
| 2 | `host0:./%s` | **dev-kit host PC** |

**Port strategy:** force device 2 and map `host0:` to a local folder that holds the user's extracted `.dat` files. Every archive then loads from disk, with no disc emulation needed.

### Other identified pieces
- `Sys_ExecWithArgs_maybe` (`0x00103D48`) builds an argument block at `0x01F80000`, turns off DEV9 (`sceDevctl("dev9x:", 0x4402)`), and launches another ELF. This is how the game returns to the menu or opens the network-settings utility.
- `PowerOffHandler` (`0x001003D8`): unmounts the HDD, turns off DEV9, powers off the CD drive, then halts.
- **Actor system:** `GV_NewActor_maybe` (`0x00122540`, size + flags), `GV_InitActor_maybe` (`0x001222E8`, act/die callbacks), `GV_DestroyActor_maybe` (`0x001224A0`). The current actor's name and function are kept in `0x0023A5F0`/`0x0023A5F4` for debugging.
- `NewMapConnect` (`0x00109178`) is a **map actor**, not networking (an earlier guess, now corrected).

## Network

The network layer has **two separate channels** on top of Sony's libeenet (version 1.1.33, a BSD-derived stack).

### libeenet socket API (identified from the BSD implementation shapes)

Every public entry point takes `eenet_api_enter` (`0x001BCAA0`, the `SceEENetThreadInfoSema` lock):

| Address | Function |
|---|---|
| `0x001BCF50` | `socket` |
| `0x001BD020` | `bind` |
| `0x001BD590` | `send` |
| `0x001BD640` | `sendto` |
| `0x001BD9D8` | `recv` |
| `0x001BDA88` | `recvfrom` |
| `0x001BDFA0` | `setsockopt` |
| `0x001BE648` | `select` |
| `0x001BF2E0` | `close` |
| `0x001A0DA8` / `0x0019D6E0` | `htons` |
| `0x001C05D8` | `sceEENetGetIfinfo` |

`ghidra/scripts/ReportNetApiUsage.java` checks every reference to all 35 API functions, including function-pointer references. **Game code uses only `socket`, `bind`, `setsockopt`, `sendto`, `recvfrom` and `close`.** All TCP use goes through the KMsg library below.

### Channel 1: in-match traffic, peer-to-peer UDP (game code `0x0016C000`–`0x0017FFFF`)

- `Net_UdpOpen` (`0x0016DF68`): `socket(AF_INET, SOCK_DGRAM)` bound to the local IP, **default port `0x2BAD` = 11181**. Socket option `SOL_SOCKET`/`0x1009` = 1 (probably non-blocking). Optionally records a **server IP and port** (`g_NetServerIp`/`g_NetServerPort`). State goes from 5 to 6.
- **Peer table** `g_NetPeers` (`0x0023BFA8`): **16 slots × 0xA0 bytes**. Slot offsets: `+0x00` state (more than 1 = active), `+0x10` flags (bit `0x4` = port learned), `+0x12` port, `+0x14` IPv4.
- `Net_UdpSendFrame` (`0x0016E208`): each frame, builds each active peer's packet (`NetPeer_BuildPacket_maybe`, 16 KB scratch buffer) and `sendto`s it. It keeps send/receive bytes-per-second stats, counting 46 bytes of header overhead per packet.
- `Net_UdpRecvFrame` (`0x0016E440`): drains `recvfrom(..., MSG_DONTWAIT=0x80)` into a 1,400-byte buffer.
  - It matches the sender IP to a peer. **It learns the peer's source port from the first packet**, which is how it copes with NAT; after that, a port mismatch is dropped.
  - Matched packets go to `NetPeer_ParsePacket_maybe`.
  - **Slot 15 is the accept slot:** a valid handshake from an unknown IP creates a peer (`NetPeer_Create_maybe`) and calls `g_NetOnNewPeer`.
- `Net_ServerHeartbeat` (`0x0016ED00`): every 25 seconds or more, sends a **20-byte UDP packet to the server**: `htons(1)`, `htons(0)`, two 64-bit timestamps, with bytes mixed with `g_NetHeartbeatKey6`/`Key4`. Probably keeps the NAT mapping alive or lets the server see the player's public address.
- `Net_WaitLinkEvent` (`0x0016CD50`): waits for network control events. It returns `0x1000` on timeout (counted in 60ths of a second), `0x2000` on a pad cancel, and `0x4000` if the cable is unplugged (`smap0` link status via `sceEENetGetIfinfo` code 6).

### Channel 2: server and lobby, TCP message protocol ("KMsg", SDK-side library `0x0018F000`–`0x0019A000`)

No strings, but the structure is clear:

- `KMsg_PollConnections` (`0x0018F190`): `select()` over **up to 3 TCP connections**, then reads the ready ones.
- `KMsg_Recv` (`0x001999B8`): non-blocking `recv` of a **24-byte header**, **XORed with the repeating key `5A 70 85 AF`** (`g_KMsgXorKey`, `0x00278A18`):

  | Offset | Size | Field |
  |---|---|---|
  | 0 | u16 BE | command |
  | 2 | u16 BE | payload length |
  | 4 | u32 BE | sequence |
  | 8 | 16 bytes | hash (MD5-sized, probably a checksum) |

  Then a payload of up to **0x400 bytes**. Each message/connection struct is 0x480 bytes, with a state halfword at `+0x458` (5/6 = reading header/body).
- **Sending:** `KMsg_Init` → `KMsg_SetCommand` (e.g. command `0x4340` in `0x001959B0`) → `KMsg_PutU32` (big-endian, …) → `KMsg_Finalize` (sets length) → `KMsg_Send` (stamps the connection's next sequence number) → **`KMsg_SerializeSend` (`0x00199CF0`)**, which builds the packet:
  1. Write header bytes 0–7 big-endian: command, length, sequence.
  2. **`hdr[8..24] = MD5(hdr[0..8] ‖ payload)`.** Confirmed MD5: `MD5_Init` at `0x0019ABF0` loads `67452301 EFCDAB89 98BADCFE 10325476`.
  3. **XOR the whole packet** (header and payload) with the repeating key `5A 70 85 AF`.
  4. Call `KMsg_SendAll`.

  Receive (`KMsg_Recv`) reverses this: XOR the header, parse it, then read the payload.

#### KMsg wire format (complete for sending)

```
offset size  field (all big-endian, before XOR)
0      2     command
2      2     payload length (<= 0x400)
4      4     sequence (per connection, incremented by KMsg_Send)
8      16    MD5(bytes 0..7 || payload)
24     len   payload
then: every byte i of the packet ^= {5A,70,85,AF}[i % 4]
```

#### Connecting
- `KMsg_ConnectBlocking` (`0x0018ECD0`, `(host, port, ctx)`): opens a `SOCK_STREAM` socket. It parses `host` as dotted IPv4 (`inet_pton`); otherwise it resolves it with **`gethostbyname`**, unless `ctx` already holds a hostent. Then it calls **`connect` (`0x001BD420`)** and stores the socket in `ctx[0]`.
- `KMsg_ConnectAsync` (`0x0018EF58`, `(host, port, ctx, max_polls)`): the first call spawns `KMsg_ConnectThread` (16 KB stack, semaphore) and returns `-0x66` (pending). Later calls check the semaphore and return the connect result, or cancel after `max_polls`.
- Two entry points lead into it:
  - `KMsg_ConnectExplicit` (`0x001917C8`, `(ctx, host, port, polls)`), on connection slot 0.
  - `KMsg_ConnectListed` (`0x00190A38`, `(ctx, kind 0..2, …)`), which uses a **server list in the context**: count at `+0x1374`; 0x30-byte entries holding a slot index at `+0x137C`, a **17-byte host string** at `+0x1391` (sized for a dotted IPv4 address) and a port at `+0x13A2`. Probably filled from server responses. Wrappers: `_Kind1` (`0x00192618`), `_Kind2` (`0x00197670`).
- **Solved with PCSX2 savestates (see "Runtime code" below).** The callers are in runtime-loaded code: `0x00354FD4` → `KMsg_ConnectExplicit`, `0x003555A4` → `_Kind1`, `0x003567B0` → `_Kind2`. The first server is **`mgs3sgate02.konamionline.com`, TCP port 5731** (the gateway).
- *(Earlier finding, kept for the record:)* none of these entry points is referenced anywhere in `MGS3_N.ELF`. Checked: Ghidra references, raw `jal`/`j` words, stored pointers, and `lui`+`addiu`/`ori` address construction. The game only uses KMsg's polling, request and close functions (e.g. `KMsg_CloseKind2_maybe` from `Lobby_Leave_maybe`).
- **Working hypothesis:** the connect calls live in **runtime-loaded code**, probably an online-menu or login overlay inside `STAGE_N.DAT`. That archive has entropy 8.00 throughout (encrypted or compressed), so a byte scan for `jal` words can't see into it (`tools/scan_jal.py` found only one unaligned false hit). `SLOT_N.DAT` is partly plain (entropy ~1.7–6.3) and had no hits.
- **To confirm:** dump EE RAM from PCSX2 (savestate or debugger) while the online menu is open. Look for code outside `0x00100000`–`0x00278A20` calling `0x001917C8`/`0x00192618`/`0x00197670`, then read the host string passed in. The emulator plugin's `PCSX2SaveStateImporter.java` script can load a savestate straight into Ghidra.
- **One wrapper per request:** many small functions spaced 0x18 bytes apart at `0x001982B0`–`0x00198EC0` each call `KMsg_SendSimple_maybe(conn, cmd)`. For example, `0x00198B68` sends command `0x21`. Game functions `0x00175B60`–`0x001773A8` call them, most of all `Lobby_Update_maybe` (`0x001768B0`).

This 24-byte header layout (command/length/sequence/16-byte hash, XORed with a 4-byte key) is worth comparing with what the revival community has documented for Konami's MGO servers.

### Servers (from RAM at the lobby screen)

| Host | Port | Protocol | Purpose |
|---|---|---|---|
| `mgs3sgate02.konamionline.com` | **5731** | TCP (KMsg) | gateway, the first connection |
| `mgs3sstun.konamionline.com` | **3478** | UDP | **STUN** (NAT and public-address discovery: the "Checking UDP port..." screen) |
| from the gateway's server list | ? | TCP (KMsg) | `_Kind1` / `_Kind2` connections (lobby/game?) |

- Both hosts are resolved with `gethostbyname`, so the revival setup works by redirecting these Konami DNS names. **A PC port can keep the original hostnames and ports** and works with whatever DNS the revival community uses.
- After the UDP check, `g_NetUdpState = 6` and `g_NetServerIp`/`g_NetServerPort` = the STUN host's resolved IP and port 3478. **`Net_ServerHeartbeat` is therefore STUN-style traffic**, not a game-server heartbeat.
- The host names come from a **tag-length-value config record**: `07 1D "mgs3sgate02…"`, `07 1B "mgs3sstun…"`. Each length counts the terminator. A URL path fragment (`…/us/mgs3/`) comes before them, and the surrounding bytes look encoded. There are two copies in RAM (`0x0130BB44`, `0x01AF65CC`). The working config struct is at `*(0x002DA768)` = `0x01322260`, with the gateway host at `+0x1F3` and its port at `+0x274`.
- A `savemgo.com` string is also in RAM at the lobby, probably text sent by the revival server.

### Not found yet
- The P2P packet format (`NetPeer_BuildPacket_maybe` / `NetPeer_ParsePacket_maybe`).
- The KMsg command table (request wrappers plus the receive-side dispatcher).

## Runtime code (overlay)

**Most of the game isn't in `MGS3_N.ELF`.** At the Online Mode screens, EE RAM holds about **2.8 MB of code at `0x0031A000`–`0x005DC000`**, plus about 196 KB at `0x005E0000`–`0x00611000`, above the executable's `.bss`. It's already resident at the DNAS license screen. The main executable (1.5 MB) is the engine core, the SDK and the network libraries; the online menus (connect, lobby selection) live in this runtime-loaded code.

- **Source:** probably `MGS/NET/STAGE_N.DAT` (entropy 8.00, encrypted or compressed). Not confirmed yet; we haven't found the loader.
- **Evidence:** PCSX2 v2.8.2 savestates in `savestates/` (git-ignored):
  - `before` = DNAS EULA
  - `during` = "Connect to Network: Checking UDP port..."
  - `after` = "Select Lobby" (a live revival server listing `SNAKE` with 4 players and `DEV` with 0)

  The executable's code in RAM matches the unpacked image apart from about 700–800 changed data words.
- **Tools:** `tools/p2s_extract.py` unpacks `.p2s` (a ZIP whose entries use method 93 = Zstandard; needs Python 3.14 stdlib `compression.zstd`) into `eeMemory.bin` etc. under `disc/savestates/`. Runtime symbols are kept in `ghidra/symbols_ram.txt`.
### Ghidra RAM program (`ram_after.bin`)

`ghidra\analyze_ram.cmd disc\savestates\after\ram_after.bin symbols_ram.txt` imports the lobby snapshot's EE RAM `0x00100000`–`0x00620000` raw at its real address:
- `SetupRamImage.java` sets `gp` and seeds functions at every `jal` target: 9,539 targets, 9,537 seeded.
- Analysis takes about 56 seconds and finds **12,582 functions** (3,794 of them belong to the executable) and 3,286 strings.
- Both symbol files are applied.

Use `set MGO_PROG=ram_after.bin` with `decompile.cmd` / `run_script.cmd`. Reports go to `ghidra/out/ram_after/`.

### Online-mode module (OLM)

Actor constructors reference their own name strings (data around `0x00611D00`–`0x00616000`), which gives the screen flow:

`NewOLMLoad` → `NewOLMStartMenu` → `NewOLMNetMenu` → `NewNetConfLoad`/`NewNetConfCheck` (memory-card network settings, `BASLUS-21359`) → `NewDnasEULA` → `NewOLMDnasCheck` → `NewOLMAgreement` (`text/policy_us_en.txt` …) → `NewOLMAccount` → `NewOLMNetConnect` → `NewOLMPortCheck` → `NewOLMConnectServer` → `NewOLMLobbyMenu` → `NewOLMQuickJoin` / `NewOLMJoinGame` / `NewOLMCreateGame(2)` → `NewHostJoin`

Side screens: `NewOLMPersonalData`, `NewOLMPlayerData`, `NewOLMFriend`, `NewOLMRankingList`, `NewOLMGameOption`, `NewOLMWall`, `NewOLMSave`, `NewSoftwareKeyboard(_EU)`. Addresses are in `ghidra/symbols_ram.txt`.

The gateway connect (`Online_ConnectGateway`, `0x00354F90`) lies inside `NewOLMAccount`'s code range, so **the gateway session starts at account login**.

### Channel 3: HTTP (web services)

These endpoints are appended to the configured **web base URL**, with form-encoded parameters:

| Path | Parameters | Purpose |
|---|---|---|
| `reguser/reguser.html` | `name`, `passwd`, `pname` | register account |
| `reguser/deluser.html` | `name`, `passwd` | delete account |
| `reguser/chgpswd.html` | `name`, `passwd`, `pswdnew` | change password |
| `rank/mg3getrank.html` | `term`, `rule`, `skey`, `from`, `records`, `pid` | rankings |
| (`HTTP_GetdocStart`) | | documents |

- **SSL:** a VeriSign certificate chain is in RAM, so the HTTP client supports SSL. The original production base URL is HTTPS.
- **Sockets:** the runtime code has **its own thin wrapper table over libeenet** at `0x006056A8`–`0x00605860` (`RtSock_*`). It covers `socket`, `bind`, `connect`, `send`, `recv`, `sendto`, `recvfrom`, `setsockopt` and shutdown/close, plus API functions not yet named (`0x001BD0E0`, `0x001BD170`, `0x001BE0B0`, `0x001BE2E0`, `0x001BE3E8`).
- **A second direct socket user** at `0x00601088`–`0x00602558` mixes UDP and TCP, and SOAP envelope templates sit near `0x00640000`. That fits **UPnP** (`mrdUPnP` 0.0.1.00 DEBUG, 2005-10-18, `portcheck.c`): SSDP discovery over UDP, then SOAP over HTTP to the router.

### Config environments (TLV record in RAM, original game data)

The record uses entries of the form `… 07 <len> <string>`, each length counting the terminator. Two copies sit at `0x0130B9xx` and `0x01AF65xx`. It holds several environments:
- Konami internal hosts: `http://mania.konami/olc_1015us/`, `http://abjure.konami/mgs3/`
- Development server: `http://<dev-server-ip-1>/mgs32/`, with IPs `<dev-server-ip-1>` and `<dev-server-ip-2>`
- **Production:** web `https://mgs3sweb.konamionline.com/us/mgs3/`, gateway `mgs3sgate02.konamionline.com`, STUN `mgs3sstun.konamionline.com`

**Revival cheat file** (PCSX2 pnach `SLUS-21243_D46FD7EB.pnach`, in the user's PCSX2 `cheats` folder). Every patch is conditional on `*(u16*)0x01322414 == 0x7474`, i.e. the online config is loaded:
- **disable-dnas:** `0x0036B1E8` becomes `li v0,0; jr ra` (`Dnas_Check_maybe` always succeeds).
- **disable-crypto:** `0x00199F38` becomes `jr ra`. That's **`KMsg_BlowfishPayload`**, so payloads go unencrypted. The XOR and MD5 header steps still apply.
- **url-rewrite:** writes `ttp://savemgo.com/us/mgs3/` at `0x01322414` (the working config's web base), which explains the URL below.
- The gateway and STUN hosts aren't patched, so they must be redirected some other way (DNS). Unconfirmed.

**For the port:** build these three behaviors in as options. DNAS skipped always; KMsg crypto on/off; web/gateway/STUN hosts configurable.

**In the revival session, the working config** (`*(0x002DA768)` = `0x01322260`) holds **web base `http://savemgo.com/us/mgs3/` at `+0x1B3`**: plain HTTP on the revival domain. The gateway and STUN names stay Konami's, presumably redirected by DNS. Something in the revival setup overrides the web URL at runtime; we haven't identified what. For the port, the web base, gateway and STUN hosts should become **user-configurable settings**.

- **For the port:** a static recompiler has to cover this code too. Either find the loader and decryption, so the code can be extracted from the disc like the executable, or (as a stopgap) take it from a RAM dump. That needs care, since overlays may differ per screen.

## Archives and overlays (solved)

**The runtime code is section `0x7F010000` of the active stage, copied verbatim to `0x002DA680` (`g_OverlayBase`).**

Verified byte for byte against the savestates:

| Section | Snapshot | Identical words at `0x002DA680` |
|---|---|---|
| `ntmenu2` | menu (`after`) | **100.0%** |
| `n012a` | `in-game` (own room) | **99.7%** (the rest is runtime data) |
| `n032a` | `room-joined` | **99.8%** |

The online menus are stage `ntmenu2` (3,584,000 bytes of code and data); each match map is an `n0xxa` stage (about 2.6 MB).

### Load path (all in `MGS3_N.ELF`)
- `GameThread` → `ParseLaunchArgs_maybe` → **`Archive_LoadToc`** reads and decrypts each open archive's TOC.
- **`GM_StartLoader(name)`** (actor) → `StageLoader_Init` → **`Stage_BeginLoad(name)`**:
  1. `Archive_FindFile(name)` gives the absolute sector
  2. `Stage_NameHash(name)` gives the stage key
  3. a streaming read with `Stage_ReadCallback`
- `Stage_ScheduleSections` lists the stage's `0x7Fxxxxxx` sections. `Stage_LoadSectionAt` sends **`0x7F010000` to `0x002DA680`**.
- **`STGDEC`** is a worker thread (`Stage_IoThread`, created by `Stage_InitWorker`, driven by a semaphore). Mode 1 = `Stage_InflateSection`, mode 2 = `Stage_RawSection`.
- `g_CurrentArchiveSlot` (`0x00229BF0`; formerly `g_CurrentDisc_maybe`) selects which of the two open archive TOCs to search.

### Format (STAGE*.DAT)

All three cipher layers use the same LCG-XOR (`Archive_DecryptWords`): for each 4-byte LE word, `w ^= s; s = s*0x02E90EDD + c`. A trailing partial word is XORed as if it were a full word.

1. **Archive TOC** (sector 0): `u32 K` (plain; it's the build timestamp, e.g. `0x438EF924`). The keystream starts at `s = K`, `c = K ^ 0xF0F0`. It decrypts 12 header bytes (`w1 >> 16` = TOC sectors, `w2 & 0xFFFF` = count), then `count` × {`char name[16]`, `u32 sector offset`}.
2. **Stage header:** `h = Stage_NameHash(name)` (24-bit: `h = ((h<<5 | h>>19) + ch) & 0xFFFFFF`, 0 → 1); `c = h*0x81 + 0x7A88FB59`; `s = h*0x81 + K − 0x5876DA27`. Decrypted: `u32 count` · `count` × {`u32 id`, `u32 value`}.
   - `id 0x7Fxxxxxx` (except the `0x7F000000` marker) = **section**, value = uncompressed size
   - a following `0x7Exxxxxx` = compressed, low 24 bits = compressed size
   - `0x01`/`0x03…` + 24-bit name hash = **files**, value = offset inside the decompressed section (the stage's own name hash appears as a type `0x01` entry)
3. **Section data:** follows the header (rounded up to a sector), back to back, each taking `ceil(size/0x800)` sectors. **Compressed sections:**
   - key from their own first u16: `k = u16 ^ 0x9385`, `s = k | (k ^ 0x6576) << 16`, `c = k*0x116`
   - decrypt, then **first u16 += 0x8F3** (restores the `78 9C` zlib header)
   - **zlib 1.1.3 inflate**
   - Verified: `r_menu_n` section `0x7F000003` inflates to exactly the announced 6,239,600 bytes.

Sections seen:
- `0x7F010000`: the code overlay (4 KB in `r_*` stages; MBs in `ntmenu2`/`n0xxa`/`init_n`)
- `0x7F000003`: large resource blocks (`r_*`, 6–8 MB)
- `0x7F000002`: resources
- `0x7F000010`: raw (about 1 MB, not compressed)

`SLOT*.DAT` uses a **different format** (its header doesn't decode this way); not analyzed yet.

### Tools
- `tools/dat_toc.py <iso> MGS/NET/STAGE_N.DAT` lists an archive's TOC.
- `tools/stage_extract.py <iso> MGS/NET/STAGE_N.DAT [stage…] --out disc/stages/STAGE_N` writes every section. Output is git-ignored and large: all of `STAGE_N.DAT` is several hundred MB.

### Overlay header (first 0x18 bytes of every `0x7F010000` section)

| Offset | Meaning | `ntmenu2` | `n012a` |
|---|---|---|---|
| `+0x00` | load address | `0x002DA680` | `0x002DA680` |
| `+0x04` | end of loaded image | `0x006452C0` | `0x00557F40` |
| `+0x08` | **end of zero-filled area** (`Overlay_Activate` clears `+0x04`..`+0x08`) | `0x007011DC` | `0x00562D1C` ✓ (= last differing byte in `in-game` vs menu) |
| `+0x0C` | → **command table** (`0x002DA698`) | 21 entries | 132 entries |
| `+0x10` | entry function (also listed in the table) | `0x00347F70` | `0x002FBC00` |
| `+0x14` | another code pointer | `0x00610F90` | `0x00534840` |

- **Command table:** `{u32 id, u32 handler}` pairs, terminated by handler = 0 (`Overlay_CountCmds_maybe`). The IDs are unique 24-bit name hashes (same function as `Stage_NameHash`): `assert` and `rand` resolve. So this is most likely the **stage's script command table**. Handlers can be in the overlay or in the executable (4 of `ntmenu2`'s 21; e.g. `0x0017A180`). `NewVoxManager_Gcl` is one of `ntmenu2`'s handlers.
- `Overlay_Activate` (`0x00104AE0`) clears the zero-fill area and sets `g_OverlayCmdTable` (`0x002C52C8`). `Overlay_CopyFrom_maybe` (`0x00104A38`) copies an overlay that's already in memory to `0x002DA680`.

### Disc-only Ghidra programs (no savestates needed)

```bash
python tools/build_stage_image.py "<iso>" MGS/NET/STAGE_N.DAT ntmenu2 disc/stage_ntmenu2.bin
ghidra\analyze_ram.cmd disc\stage_ntmenu2.bin symbols_ram.txt      # menu overlay: apply menu names too
ghidra\analyze_ram.cmd disc\stage_n012a.bin                         # match stage: executable names only
set MGO_PROG=stage_ntmenu2.bin & ghidra\run_script.cmd ApplyOverlayHeader.java
```

| Program | Functions | Notes |
|---|---|---|
| `stage_ntmenu2.bin` | 12,586 | same as the savestate-based `ram_after.bin`; code region 100% identical; all 67 menu names apply |
| `stage_n012a.bin` | 9,753 | a match map |

`ApplyOverlayHeader.java` labels the header, `Ovl_Entry` and every table handler (`Ovl_Ctor_<id>` unless already named), and writes `ghidra/out/<program>/overlay_header.txt`.

### What this means for the port
- **All runtime code can be extracted statically from the disc.** The recompiler input is `MGS3_N.ELF` plus each stage's `0x7F010000` overlay at `0x002DA680`. Overlays are mutually exclusive (one stage at a time), so they can be recompiled as separate modules that share the same address range, switched by `Stage_LoadSectionAt`.

### What this means for the port
- **libeenet goes away.** Map the six UDP calls and the KMsg library's `send`/`recv`/`select` straight onto OS sockets. A port doesn't need DHCP, PPPoE, routing, the SMAP driver or DNAS.
- **The protocol code stays:** `Net_*`, `NetPeer_*`, `KMsg_*` and the lobby logic. Port it as-is so it stays wire-compatible with revival servers and with PS2 players.

## Next steps

1. ~~Disassemble the unpacker stub and confirm the load address.~~ Done.
2. ~~Create the Ghidra project and set `gp`.~~ Done (`ghidra\analyze.cmd`).
3. ~~Find the game's own network code.~~ First pass done (see Network).
4. ~~Find the TCP `connect`, its caller and the server address.~~ Done: gateway `mgs3sgate02.konamionline.com:5731`, STUN `mgs3sstun.konamionline.com:3478`, called from runtime code.
4a. ~~Load the `after` RAM dump into Ghidra.~~ Done (`ram_after.bin`, 12,582 functions; OLM screen flow, HTTP channel and config environments identified).
4c. ~~KMsg command table; what rewrites the web URL.~~ Done: **[KMSG_COMMANDS.md](KMSG_COMMANDS.md)** (3 slots, 43 request functions, 58 handlers, Blowfish on a few messages). The URL is rewritten by the revival pnach.
4d. ~~Decode the gateway payloads.~~ Done and checked against the lobby snapshot: `0x2005` = **server list** (types 0 gate, 1 account, 2 lobby; with player counts), `0x2008` = **news**. See KMSG_COMMANDS.md. **Slot 1 = account server, slot 2 = lobby server.** The gateway has no login message; authentication must happen on the account server (`0x3001`–`0x3004`, `0x3003` encrypted).
4e. ~~Decode the account server login.~~ Done and checked against the snapshot: hello → 16-byte challenge → login = username + `MD5(user ‖ challenge ‖ pass)` → result + 16-byte session token → player ID + persona name. The lobby login sends player ID + token. The Blowfish key is static (56 bytes in the executable). See KMSG_COMMANDS.md "Login".
4f. ~~Decode the lobby server's `0x41xx`–`0x47xx`.~~ Layouts extracted for all 33 requests and 40 handlers. Game list, create game, my game's details (incl. password) and game details by ID were checked against the `lobby-menu`/`in-game` savestates. See KMSG_COMMANDS.md "Lobby payload layouts".
4g. ~~Confirm game list, join reply, hand-off.~~ Done with the `join-menu`, `host-info`, `player-list` and `room-joined` savestates:
   - game list entry layout with rule/map/player-count fields
   - rule and map ID tables
   - player records with play time in seconds
   - `0x4321` = host WAN + LAN address/port
   - HostJoin picks LAN when the host's WAN IP equals our STUN public IP, then `NetPeer_Create` with a 5-byte hello `{2|3, playerId}`
   - the menu module is unloaded during matches

   See KMSG_COMMANDS.md.
4h. ~~Decode the P2P match protocol.~~ Transport, packet layout, scrambling, 10-byte MD5 MAC, shuffle, message framing, reliable/ack scheme, handshake and key exchange are done and checked against `room-joined`/`in-game` peer slots. See **[P2P_PROTOCOL.md](P2P_PROTOCOL.md)**.
4i. Remaining protocol work: the P2P compression algorithm and the in-match **message types** (needs a capture: e.g. dump `Net_UdpRecvFrame` buffers across a few savestates mid-match), and the unexplained game-list fields.
4j. ~~Overlay loader~~ (step 4b): **solved**. Three-layer STAGE*.DAT format decoded; runtime code = stage section `0x7F010000` at `0x002DA680`, verified 100% / 99.7% / 99.8% against the savestates. See "Archives and overlays".
4k. ~~Import overlays from the disc.~~ Done: `tools/build_stage_image.py` + `analyze_ram.cmd` give disc-only programs (`stage_ntmenu2.bin`, `stage_n012a.bin`). The overlay header and command table are decoded, and `ApplyOverlayHeader.java` labels them.
4k2. Still open: `SLOT*.DAT` format; the file entries inside sections (type `0x03` = name hash + offset); the meaning of header `+0x14`; resolving the command-table IDs (needs the script interpreter's name list, or script data that references them).
4l. ~~Stand up a minimal runtime.~~ **Started: `runtime/` (`mgo1-run`, see runtime/README.md).** An EE interpreter + HLE kernel built with the project-local toolchain (`toolchain/`). It boots `_start` → `_InitSys` (SDK kernel patching works against an HLE syscall table) → `main` → **`GameThread`**. It stops at the first VU0 macro instruction (`CFC2` at `0x00185DD8`).

## Port roadmap (from the runtime's first stop)

1. ~~**VU0 macro mode**~~: done (`runtime/src/vu0.*`). The boot gets past `GameThread`'s VU0 init and into SIF setup.
2. ~~**IOP / SIF HLE**~~: core done (`runtime/src/iop.*`). It covers the SIF handshake, RPC bind/call/rdata with interrupt-driven replies, the IOP reboot cycle, and the LOADFILE version check plus module loads. The boot reaches `DEV9.IRX` and file-I/O init (server `0x80000001`). The protocol is documented in `ghidra/symbols.txt` ("PS2SDK SIF") and runtime/README.md. Still to do: real RPC servers for the IOP-side calls the game makes: `Dnas_RebootIop` (IOP reset with `DNAS300.IMG`), `sceSifInitRpc`, module loads (`DEV9`, `MODNCD.IPK`). On the PC, these become no-ops or emulated RPC servers. File I/O comes first: `cdrom0:` reads mapped onto the ISO or extracted files.
3. ~~**Interrupts and timing**~~: done (`runtime/src/devices.*`). EE timers, INTC registers, `_EnableIntc` mask, VBlank (NTSC), INTC handler delivery and idle skipping are in place. The SDK alarm system (`Timer2_*`, `SetAlarm_sdk`, `DelayThread_sdk`) runs.

**File I/O server (IOP RPC `0x80000001`): done** for open/close/read/lseek on `cdrom0:` (`runtime --iso`). `MODNCD.IPK` loads, then `PLD.IRX`. Protocol notes, kept for the other functions:
- **init fn 255:** send {EE buffer `0x002C0B80`, `0x002C0FC0`}; reply word 0 must be **`"3000"`** (`FileIO_VersionMismatch`). Reply word 1 == 2 selects multi-buffer mode.
- **requests** (fn 0 = open; others to map: close, read, lseek, …): the immediate 4-byte RPC reply must be non-zero = "accepted".
- **completion:** the IOP later sends command **`0x80000011`** after writing a record at `0x002C0B80` (`+0x440*n`): {result, op type, dest pointer, size, data…}. `FileIO_CompletionHandler` copies the data and the caller wakes on its semaphore (sema id = word 0 of the request).
- Request layouts: open fn 0 (`+0xC` mode, `+0x14` path), close fn 1 (`+0xC` fd), read fn 2 (`+0xC` fd, `+0x10` EE buffer, `+0x14` size), lseek fn 4 (`+0xC` fd, `+0x10` offset, `+0x14` whence). For read, the IOP writes the data straight to the EE buffer (DMA) and the record's head/tail byte counts are 0.

**DMA controller: done** (`runtime/src/devices.*`). Graphics init's VRAM clear (16 GIF chain transfers, 4 MB) completes and `sceGsSyncPath` passes. GIF/VIF data is counted but not yet drawn; a GS emulation/renderer is still roadmap item 5.

**Network wait: solved (it was the alarms).** `Net_StackInit` calls `Net_WaitLinkEvent(1, 300 = 5 s, ...)`, whose delay is `DelayHsync` → **SetAlarm**. `_InitSys` replaces SetAlarm/iSetAlarm (`0xFC`/`0xFE`) and ReleaseAlarm/iReleaseAlarm (`0xFD`/`0xFF`) with kernel-mode code that hooks the real kernel's timer-3 interrupt. The runtime now implements those syscalls natively (HSYNC = 18,743 EE cycles), and the wait times out as on a console with no cable. Making a network interface appear (IOP → EE RPC from the `ent_smap`/`ent_ppp`/eenetctl IOP side) is still to do, for the network work proper.

**`jsifman`: Konami's EE↔IOP channel** (`JSif_*` in ghidra/symbols.txt). The IOP module is inside the encrypted `MODNCD.IPK` (unpacked on the IOP by `PLD.IRX`), so it's emulated from the EE side in `runtime/src/jsifman.cpp`.
- **Transport:** user SIF commands (cid 0..2) with a sub-operation in the header's opt word. Handshake: the EE registers handlers, then sends `SET_SREG(8, mask)`; the IOP answers `SET_SREG(8, its mask)`. The EE waits for bit 2 (stream) and bit 1 (sound).
- **cmd 2, disc streaming.** Status block S at `0x2028DB80` (uncached). `S[0]` bits 19–23 = busy | sub << 20, cleared by the IOP. S+0x10 = result. Slot n = S+0x20+n·0x20 = {lsn, dest, done, chunk, total, busy (0x80000), flag}; callbacks are at S[0x20+n] (args at S[0x23+n]).
  - Sub-ops: 8 init, 6 open (path → LSN), 1 read, 2 continue, 4 cancel, 5 read clock (`sceCdCLOCK`, BCD), 3 and 0xB not yet understood.
  - Reads: the IOP fills chunks straight into EE memory and sends cmd 1 with opt `(slot<<16)|1`. The EE calls the slot callback (which may change `total`, as the archive TOC reader does after the first sector) and answers sub 2.
- **cmd 1 sub 0, sound driver setup.** Status block `0x2023DA80` (0x40C) is mirrored by the IOP driver. Command ring `0x2028DD80` = u32 write index + 256 × {cmd, a, b, c}, polled by the driver. `Snd_Command` (`0x00180C98`) decodes `cmd >> 24`. Bank load = `0x4C`; `0x4D` waits until the driver state (+0x80) has shown busy and then idle (0/2).
- **Archives are opened by path but read by absolute disc sector:** `JSif_Open` on `cdrom0:\MGS\NET\STAGE_N.DAT;1` returns the file's LSN, and the TOC entries are sector offsets from it. On the PC this maps directly onto the ISO, or onto extracted files with a sector → file table.

**Other things the boot needed:**
- `BC0F` (COP0 condition = D_PCR/D_STAT DMA completion).
- The full MMI halfword/word multiply and saturation set (`PMULTH`, `PMFHL.SH`, ...).
- `iGetThreadId` (−0x2F).
- The `dbcman` version reply (3.20).
- **A real clock**, because of an anti-cheat **buffer shuffle in the first stage overlay** (`0x002FD3xx`). It moves four buffers (0x3178/0x3178/0x1800/0x1800 bytes) to `0x002C5EC0 + (Clock_Now() % 256) * 4`, using C's signed `%`. With the console clock at zero, `Clock_Now()` is −86400, the offset goes negative, and the copy lands on the top-heap allocator pointers (`0x002C5E10/14`). `TopHeap_Walk` then loops forever.

**Current state: the main loop runs; next is graphics.** After stage loading the game runs its main loop. It sends display lists over VIF1 every frame (VU1 microcode drawing, PATH1) and ticks the sound driver. Each frame ends with a GS FINISH, and the GS interrupt handler (`Gs_IntcHandler` `0x00126C70`, cause 0) sets frame event bit 2 when CSR bit 1 is set. With no GS, `Gfx_WaitFrameEvent` times out and the loop crawls (about one frame per 25 VBlanks). Pad servers answer zeros, so no input.

**Graphics: first frame.** `runtime/src/gs.*`, `gs_mem.cpp` and `vu1.*` now model VIF1, the GIF, the GS (registers, swizzled 4 MB memory, transfers, a basic rasterizer) and VU1 micro mode. What the game does per frame:
- **Pacing:** four render passes, each one VIF1 DMA chain ending in a GS SIGNAL + FINISH. `Gs_IntcHandler` (`0x00126C70`) counts FINISHes, and after the fourth sets frame event bit 2. The VBlank handler sets bit 1 once its frame counter reaches the threshold at `0x0023B8F8` (1 = 60 fps). `Gfx_WaitFrameEvent` waits for both bits (AND mode). The result is a steady 60 fps, one frame wait per VBlank.
- **Display:** double-buffered CT32 frames, 512 wide, 448 lines (interlaced frame mode, SMODE2 = 1). The game draws into FBP `0x80` (`FRAME_1`) and shows FBP 0 (`DISPFB1/2 = 0x1000`, `PMODE = 0x8027`).
- **VU1:**
  - VIF1 re-uploads microcode (MPG) every frame and starts about 80 programs per pass. Entry points include `0x768`, `0x970` and `0x13E8`.
  - The programs build GIF packets in VU memory and XGKICK them (PATH1): mostly sprites plus some triangles. Fonts are 4-bit textures with a CT32 CLUT.
  - **The microcode depends on result latencies.** It reads MAC flags four instructions after the producing FMAC op (`FMAND` after `SUB.x vf0, ...` with other flag writers in between), and Q seven instructions after DIV. These latencies are modelled; with instant flags a loop at `0x1588` never exits.
- **PATH2 (VIF1 DIRECT):** image uploads (about 700 KB per frame, CT32 64x256 blocks and T4 data) and a few untextured sprites.
- **What the first frame shows:** the game's own error screen, "The Network Adaptor (Ethernet/modem) (for PlayStation®2) is not correctly connected to the PlayStation®2 console. (1)". That's the correct reaction to the HLE IOP never presenting a network interface, and it confirms the boot path, stage code, VU1 drawing and text rendering. Images go in the git-ignored `disc/` (`--screenshot disc/frame.png`).

**Network adapter: presented through HLE hooks** (`runtime/src/hle.*`, `net.cpp`). The game's own TCP/IP stack (libeenet) gets its interfaces from the EE-side SMAP driver (`ent_smap`). That driver talks to undocumented IOP modules inside the encrypted `MODNCD.IPK`, through `smap_rpc_server()` and `sceEENetNotifyEEDriverIsReady`. eenetctl's thread (`0x0018D670`) polls libeenet's interface list and calls the registered handlers through `0x0018CB08 (name, index, event)`. The game's handler `0x0016CB78` turns events into `g_NetEventFlags` bits (`0x0023C008`): event 1 → 0x1 (plus per-interface bits in `0x0023C02C`, name table "smap0", "ppp0", "smap0"), 5 → 0x1000, 10 → 0x2, 11 → 0x4, 12 → 0x8. Rather than emulate that driver chain, `Net_WaitLinkEvent` (`0x0016CD50`) and `sceEENetGetIfinfo` (`0x001C05D8`, code 6 = link: bit 0 valid, bit 1 up) are replaced, so the boot no longer shows the "Network Adaptor not connected" error. The socket layer comes next, mapped onto PC sockets (the game uses six calls; KMsg adds connect/send/recv/select/gethostbyname).

**Memory card and network configuration: done up to the "create configuration" prompt** (`runtime/src/dbc.cpp`, `mc.*`). What the boot-time "Checking memory card (PS2)..." screen involves (overlay code, from a RAM image analysed as `ram_mc_cut.bin` in Ghidra; names in `ghidra/symbols_ram.txt`):
- **netcnfif** (`PsIInetcnfif 3020`, EE code `0x00605E00`–`0x006072C0`, RPC server `0x80001101`, 4 KB buffer at `0x006FB280`, word 0 = result).
  - Function numbers: 0 get count, 1 get list, 2 load entry, 3 add, 4 edit, 5 delete, 6 set latest, 7 delete all, 8 check capacity, 9 check additional AT, 10 check special provider, 11 init (starts `SceNetcnfifCallbackThread`, itself an EE RPC server `0x80001101` the IOP calls back with fn 12/13/14 for file access), 15 end, 100–103 get address / alloc work area / free / set env.
  - Calls go out asynchronously (no-wait + end callback `0x006071E0` that signals a semaphore). The game side is `NewNetConfLoad` / `NewNetConfCheck` (`0x00371F80` / `0x00371970`), which looks on `mc0:` / `mc1:` (table `0x002DA960`).
- **libmc2** (`PsIIlibmc2 3030`, `0x00597000`–`0x005A2200`) implements the **PS2 memory card filesystem on the EE**: superblock check ("Sony PS2 Memory Card Format ", version ≥ 1.1), indirect FAT/FAT, directory entries "." / "..". Requests are queued to `sceMc2_basic_thread` (`0x0059A448`, op 2 GetInfo … 0x21). Below that it does raw **page operations through libdbc**.
- **libdbc / dbcman** (main executable `0x00183E80`–`0x00185100`): SIO2 device sockets shared with libpad2.
  - Control server `0x80001300`: 0x80001301 create socket (`{flags, type (1 pad, 2 card), port, slot, …, name "MC2SOCKET", rbuf1, rbuf2}` → id), 0x80001302 delete, **0x8000131D find socket (type, port, slot → id or −1)**, 0x80001304 device status table (EE `0x00292940`, u32 per socket id, 1 = connected), 0x80001363 version.
  - Send server `0x8000131C`: `{socket, op, len, params}`, no-wait; results go into the socket's receive buffers (status record `{sequence, 0, status, …}` in rbuf1; page data in rbuf2 or at the EE address `P[10]`).
  - Card ops: 3 spec (512-byte pages, 16 per block, 16384 pages), 4 detect (0 none / 1 present / 2 new), 13 reset/auth, 1 read, 17 bulk read, 2 / 16 write, 11 erase, 6 / 9 / 10 / 12 misc.
  - The game's card manager (`0x00384480` struct `0x00645640`) queries SIO2 ports 2 and 3 with 0x8000131D and calls `sceMc2CreateSocket` (`0x005991B8`) when nothing is open yet.
- **Result:** the card image is an 8 MB PCSX2 `.ps2` file (528-byte pages with ECC). A fresh card is created formatted; a PCSX2 card copy works too. On a blank card the game shows **"No valid 'Your Network Configuration File' exists. Create one now? YES / NO"**.

**Pads and network configuration: done to the online Start Menu.**
- **libpad2** (main executable `0x001834A8`-`0x00183D38`, game side `0x00123328` / `0x00123448`):
  - **Sockets:** each pad is a dbcman socket (type 1, SIO2 port 0/1). Its receive buffer holds two 0x80-byte records `{u8 connected, u8, u8 data_len, u8 profile_len, u32 valid, ..., data @+0x1C, profile after it, u32 sequence @+0x7C}`, and the newer one is read.
  - **Profile:** 40 button ids. 0x00-0x0F are digital (active-low bits: select, L3, R3, start, up, right, down, left, L2, R2, L1, R1, triangle, circle, cross, square), 0x10-0x13 sticks, 0x14-0x1F pressures (right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2), giving 18 bytes.
  - **Access:** the game reads buttons through `scePad2GetButton` (`0x001838F0`), and the pressure ids per digital bit come from the table at `0x0023A630`. Activation goes through libdbc fn 0x80001303; records are used once their sequence word is non-zero, with fn 0x8000131A as the fallback query.
  - **In the menus:** NTSC-U menus confirm with **circle**.
- **Answering YES** to "No valid 'Your Network Configuration File' exists" runs **`LoadExecPS2("cdrom0:\NTCNF\MAIN.ELF")`**, Sony's network configuration utility on the disc.
- **netcnfif HLE** (`runtime/src/netcnf.cpp`):
  - Request = `sceNetcnfifArg_t {data, f_no_decode, type, addr, fname[256], usr_name[256], new_usr_name[256]}`. Types: 0 combination, 1 interface, 2 device. List entries are 0x240 bytes `{type, stat, sys_name @+8, usr_name @+0x108}`. Loaded data is `sceNetcnfifData_t` (0x1340 bytes: 19 strings of 256, then ifc_type @0x1300, mtu, idle, dev_type @0x130C, phy_config, ..., dhcp @0x1320).
  - The game's load helper (`0x00606360`) does: count/list the type 1/2 entries, find the one by user name, list the combinations, load each and match `attach_ifc`/`attach_dev` to the entry's sys_name, then load the match. `NewNetConfLoad` then uses fn 100 (address in reply word 3) + `sceSifGetOtherData` and fn 103.
  - With one combination ("Combination1": `ifc000.cnf` Ethernet/DHCP + `dev000.cnf` network adaptor) reported, **the boot reaches MGO's online Start Menu** (FIRST TIME / PLAY WITH ... SETTINGS / PLAY USING ... SETTINGS).
- **Rendering:** a depth test was added. A large diagonal band still covers part of the menu text; the cause is still to find (blend/alpha/texture details of that effect).

**Going online: up to the UDP port check** (`runtime/src/net.cpp`, sockets on Winsock; runs used `--resolve "*=127.0.0.1"`).
- **Flow seen:** Start Menu → FIRST TIME → `NewDnasEULA` (DNAS EULA, cursor starts on DISAGREE) → `NewOLMNetConnect` ("Connect to Network", the HLE netcnf entry listed, YES) → network up → DNAS check (skipped) → "Checking UDP port...".
- **Config type check** (`NewNetConfLoad` state 5, `0x00371E40`): `ifc_type` (data+0x1300) must be **2 (ppp) or 3 (nic)**, else error 0x8008 "incompatible connection device". Mode = 0 for nic, 1 for ppp (rejected, 0x8009), 2 for PPPoE (flag at +0x1325). Then `Net_IfUp(env, mode)`.
- **Main-executable network state machine** (`g_NetState` 0x0023BF68): 0 = not initialised, 1 = idle, 2 = starting, 4 = reading addresses, 5 = connected, 6 = UDP open, 7 = link timeout. `Net_IfUp` (`0x0016DB60`): from 1, apply config (`0x00176790`), eenetctl up (`0x0018E010`), enter 2. `Net_Poll` (`0x0016DCA0`) polls the event semaphore (`0x0028B530`) and flags (`0x0023C008`): 0x2 (event 10, started) → 4; 0x1000 (event 5) = failure → 1 with status at `0x0028B538`; in 4 it reads ifinfo code 5 (MAC, 6 bytes → `0x0023BF6C`) and code 8 (IPv4 → `0x0023BF78`) → 5. States 0/1 return -1 → "(425:-1) Failed to connect to network". `0x0016DC08` (named `Hdd_Unmount_maybe` before) is really interface down.
- **Init needs libeenet's own setup to succeed:** eenetctl init (`0x0018B8E0`) configures the loopback interface (socket + ioctls SIOCGIFADDR / 0x80206919 / SIOCAIFADDR 0x8040691A) and adds a route through a **PF_ROUTE raw socket** (domain 17, type 3). With the HLE these are accepted/placeholders.
- **libeenet extras identified:** `0x001BF030` = ioctl, `0x001C3438` = reentrant gethostbyname (gethostbyname at `0x001C3408` wraps it), `0x001C3E18` = inet_ntop, `0x001BCDE8` frees a thread's resolver state.
- **UDP port check** (`PortCheck_Resolve_maybe` 0x0036CB28 + mrdUPnP): resolves the STUN host from the config (+0x233), sends test packets from UDP port **5730** to it and polls `recvfrom`; in parallel **mrdUPnP** (`mrd_upnp_ps2.c`) binds UDP 1900, joins the SSDP group and sends M-SEARCH, then would SOAP `AddPortMapping` to the router. The runtime **suppresses SSDP by default** (`--allow-upnp` to enable). `mrdUPnP_StartThread` asserts that StartThread returns the thread id (it spins forever otherwise).

**Against a local server** (mgops + helpers, all on 127.0.0.1; see `docs/LOCAL_SERVER.md`):
- **STUN works with a plain RFC 3489 responder** (`tools/stun_server.py`). The NAT test (mrdUPnP, socket on UDP 5730) sends 4 Binding Requests: test I to 3478, test II with CHANGE-REQUEST 6 (IP+port), then test I and test III (CHANGE-REQUEST 2) to the CHANGED-ADDRESS (3479). Requests 1-2 carry a vendor attribute **0xF000** (8/12 bytes, starts `05 73`); a reply without anything for it is accepted.
- **Port-check state machine** (`PortCheck_Step` 0x0036D5A8, state at ctx+0x30040): 1 start (mrdUPnP command 0x1B0/0x1B5) → 3 wait for the result flag 0x10000, read NAT info (tags 0x2102 NAT type, 0x2103/0x2104 local/global IP, 0x2105/0x2106 ports) → `Net_UdpOpen` (game UDP socket, port 5730, non-blocking) → 4 `Step_StopStart`: **mrdUPnP command 0x1508 stops the library's worker thread synchronously** → 5.
- **Stopping the worker needed kernel fixes:** `mrdUPnP_StopThread` (0x005F6154) writes the worker's id to ctx+0xA7C, then polls `ReferThreadStatus` until the status word is **0 (deleted slot)**, delaying between polls; after 100 polls it calls TerminateThread + DeleteThread and expects **both to return the thread id**. The runtime reported deleted threads as dormant (0x10), so the game waited forever on "Checking UDP port...". Fixed: Exit/Terminate leave a thread dormant, Delete/ExitDelete free it (status 0), StartThread only starts a dormant thread. A related emulator bug (a thread returning from its entry function with no other thread ready re-trapped forever) is fixed too.
- **Then the web part:** HTTP GET `<web base>text/policy_us_en.txt` (180-byte request, plain HTTP/1.x on port 80, connection closed with shutdown after reading) → **"View Online Mode Terms of Use"** shows the text (2 pages, cursor on DISAGREE).
- libeenet calls identified from their pr_usrreq numbers: getsockname (PRU_SOCKADDR 15, `0x001BE2E0`, used by mrdUPnP after bind), getpeername (16, `0x001BE3E8`), getsockopt `0x001BE0B0`, listen `0x001BD0E0`, accept `0x001BD170`, shutdown `0x001BDF10`, poll `0x001BECB0` (8-byte pollfd); sendmsg/recvmsg (`0x001BD708`/`0x001BDB60`) are not emulated.

**Live window** (`--window`): frame display, keyboard/XInput as pad 1, real-time pacing. Checked: a key press posted to the window moves the Start Menu on to the DNAS EULA. Speed on the menus is 7-16 VBlanks/s (12-27%) while the EE idles ~90% of the emulated time, so GS drawing (software rasterizer) is the main cost; a GPU renderer or a faster rasterizer is the fix.

**Account creation and first login (live window, local mgops):**
- The game's HTTP client is Sony's **sceHTTPSLib 1.2.73** (overlay `0x005A....`; `User-Agent: unknown (sceHTTPSLib-1.2.73)`). Account creation = `POST <web base>reguser/reguser.html`, HTTP/1.0, `application/x-www-form-urlencoded`, body `name=%s&passwd=%s&pname=%s` (strings at `0x006138F0`/`0x00613908`, `HTTP_AccountRegister_maybe` `0x0036B708`); reply body "0" = created. The body goes out in a second `send`.
- **Per-connection threads:** `FUN_005a7dc0` creates SceHttpSendThread / SceHttpRecieveThread with semaphores IOSWait/IOSDone and IORWait/IORDone. The request thread raises its own priority by one (ChangeThreadPriority returns the old priority), signals IOSWait, waits IOSDone. **The send thread signals IOSDone only if `ReferSemaStatus(IOSDone).wait_threads > 0`** (`0x005A7BC8`): the runtime had filled only count/max_count, so the body send never completed (no error, endless wait). Fixed: ReferSemaStatus writes the whole `ee_sema_t` with the real number of waiters. `CancelWakeupThread` now clears and returns the wakeup count (it was a stub).
- **Then the gateway:** `gethostbyname("mgs3sgate02.konamionline.com")` → TCP 5731 → gate session (0x2005 lobby list → 0x2002/0x2003/0x2004, 0x2008 news → 0x2009/0x200A/0x200B, 0x0003 disconnect) → second connection, account session (0x3001 → 0x3002 salt, 0x3003 login → **0x3004 result 0**, 0x3040 → 0x3041 player info, 0x3042 → 0x3043/0x3045, disconnect). Message sizes seen by the game: 24-byte headers plus payloads of 270/419/210 (gate) and 16/20/24/4/4 (account).
- Saving the settings afterwards calls **GetOsdConfigParam2** (syscall 0x6F, extended OSD settings) from `0x001E6400`; now emulated together with SetOsdConfigParam2 (0x6E), defaults all zero.

**Lobby and hosting (live window, local mgops):**
- Lobby session: 0x3003 session check → 0x4100 (→ 0x4101 + 2× 0x4104), 0x4110 (→ 0x4111), 0x4700 (→ 0x4701), 0x4300 game list (→ 0x4301/0x4302/0x4303), ping 0x0005. **My Stats** sends 0x4102 and waits for **0x4103 + 0x4105**; upstream mgops sends a short 0x4103 only → error 1201 then 800 (patched locally, see `docs/LOCAL_SERVER.md`).
- After a server disconnect the game takes the interface down: `Net_IfDown` (0x0016DC08) → eenetctl down (`0x0018E030`) → state 3, then waits for event flag 0x4 on the event semaphore to return to state 1. The HLE now raises it (the game froze after error 800 without it).
- Hosting: create game (286-byte 0x4310) → the match code loads and uses **VU0 micro mode** (VIF0 MPG upload + VCALLMS); now emulated (`gs_vif0.cpp`, the VU micro core shared with VU1).
- The match code's `lgAudInit` (Logitech USB headset audio for voice chat; stage overlay, around `0x005458C0` in this load) binds IOP RPC server **0x50494C42** ("BLIP", lgaud.irx), calls fn 0x10 and requires version word **0x010A0600** at reply+8, else prints "wrong version of lgaud.irx! system halted" and spins forever (`0x00545A90`). HLE answers the version; other calls return zeros (no headset).

- **The match loads** (3D map and HUD drawn, with rendering errors). Per frame the match runs a network check (`0x003F2758`): `0x0016E0C8` must say the interface is up, i.e. `g_NetState >= 5` **and** eenetctl's status query `0x0018E168(ifname, 2, &v)` returns 0 with `v == 3`, else **error 5007** "Disconnected from network. Aborting game."; `0x00176898` (KMsg socket `*(0x0028C580)+0x1070 >= 0`) else error 5000. The status query searches eenetctl's interface list, which the HLE never fills, so it is hooked (type 2 → 3).

**Graphics capture / replay** (`runtime/src/gs_capture.cpp`): F10 in the window (or `--capture-at N PATH`) snapshots GS/VIF1/VU1 state and records the EE's VIF1/GIF input for 8 VBlanks into `disc/captures/`; `mgo1-run --replay PATH [PNG-DIR]` re-renders it offline (env: `MGO_PRIM_LOG=N` triangle/sprite trace with GIF path + VU1 program, `MGO_VU1_TRACE=run` per-instruction register changes for one VU1 run, `MGO_SKIP_SOURCE=hex` skip one source, `MGO_DUMP_VU1=file`, `MGO_VRAM_PNG=file`).

**Stretched in-match geometry = WAITQ timing.** The map's VU1 program (`0x1AD8`, clipper at `0x04F0`-`0x0FE0`) emits clipped triangles as fans; its output loop does `DIV Q, vf0w, vf16w` then, two pairs later, upper `MULQ.xyz vf21, vf16, Q` with lower `WAITQ` in the same pair. WAITQ stalls the whole pair, so the MULQ must see the new Q; the runtime ran the upper op first with the previous Q (fan centres got another vertex's 1/w: (-3.2, -3.07) instead of (-1.0, -0.96) → huge triangles). Fixed in `Vu1::run`; the same bug caused the **diagonal band over the menus** since the first rendered frame.
- Still visible: a faint grey dashed pattern over the match frame (separate issue). The match renders the scene to a back buffer and flips; capture at least a few VBlanks to include a flip.

**Falling through the map (collision):** the player spawned and fell out of bounds. The game's code reads VU0 macro-mode flags a lot (main executable: `cfc2 vi16` status ×22, `ctc2 vi16` ×22, `cfc2 vi18` clip ×18; match overlays more), and the runtime never computed MAC/status in macro mode (always 0). Now FMAC ops set MAC (Z/S/U/O per component) and status (+ sticky), overflow clamps to ±max, denormals flush, VDIV/VSQRT/VRSQRT set I/D, and CTC2 vi16 writes only the sticky bits. (Unconfirmed as the cause until tested in a match.)

**Falling through the floor = FSSET timing in the VU core (found with savestates).**
- Savestates (`runtime/src/savestate.cpp`): F5 in the window / `--save-state-at N PATH`, `--load-state PATH`; byte-exact round trip (same instruction count and frame). Not stored: memory card image, host sockets (placeholders), disc. Debug helpers: `--watch-mem`, `--trace-call HEX[:N]` (args + return value), `MGO_VU0_CALLS=N` (VCALLMS log with inputs/outputs), `MGO_VU0_TRACE=a-b` (per-instruction register changes for VU0 runs a..b), `MGO_FPU_CHOP=1` (round toward zero + FTZ/DAZ; no effect here).
- Player state: global `*(0x0023C798)` = control struct (MGS1's `GM_Control` shape): +0x10 position, +0x20 velocity, +0x0C/+0x0E level/height (shorts), **+0x64 floor level** (-1,000,000 = no floor), flags +0xC0/+0xC4. Movement `0x0011D770` (`GM_ActControl`-like): gravity, then floor `0x0011D488` → HZD segment test **`0x0015A590`** (VU0: vcallms 0x00/0x10/0x20 store/matrix/segment-frame setup) → `0x001597A8` (cell lists at `0x00289E40` = prop instances, `0x01318B90` = map groups) → `0x00159680` (toSPR DMA of each cell, BC0F wait) → `0x001593E0` (tree walk) → `0x00159228` (type-2 leaves: `0x0015B200` per triangle = vcallms 0x30; vcallms 0x70 → **vi1 = hit**). VU0 microcode: jump table at 0x0000; triangle test at 0x0138 (bbox reject: `FSSET 0` paired with `MADDAy.w` (segment·normal), then two SUBs, `FSAND vi1, 0x80` sticky sign).
- **Bug:** FSSET must land with the FMAC flags (4 instructions later) and *after* the flags of the FMAC in the same pair. The runtime cleared the sticky bits immediately, so the paired MADDA's negative dot product (= a front-facing hit) set sticky sign and every real hit was rejected. Fixed in `Vu1::settle` (kind 2 pending). Also fixed: XITOP in VU0 micro mode reads VIF0's ITOP.

**Speed (profiled in a match).** `MGO_PROFILE=1` (optional `MGO_PROFILE_OUT=file`) samples the emulation thread every ~1 ms; `python -I tools/profile_report.py <file> <exe>` names the samples with llvm-symbolizer. In-match savestate, 120 VBlanks:
- Before: 8.5 VBlanks/s (14%). Software GS rasterizer ~57% (triangle setup/loop, per-pixel register decoding, texture sampling, swizzled VRAM read/write), per-instruction interrupt check 11% (map lookups over 32 causes), VU1 ~15% (incl. std::vector churn for pending flags), VIF unpack 3%, **EE interpreter only ~5%**.
- After the cheap fixes (handler bitmasks, fixed VU result queue, per-primitive `DrawCtx`, edge-function triangles, early exits in `Vu1::settle`/`due_alarm`): 10.9 VBlanks/s (18%), frames byte-identical. The rasterizer is still ~60% and scales with pixels drawn.
- Ceiling estimate: with GS work fully parallel, the rest (EE + VU1 + VIF ≈ 38%) would allow ~45-50%; beyond that the EE/VU need a recompiler (or the GS a GPU renderer).
- **Threaded GS** (`gs_worker.cpp`): drawing and transfers become commands carrying their own register snapshot (`DrawCtx`) and run on worker threads; each worker draws only its own 8-row bands of every primitive, so every pixel is written by one worker in command order. The emulation thread tracks, per 8 KB VRAM page since the last barrier, who wrote it (frame/Z layout or a whole-primitive command) and whether it was read as a texture/CLUT/copy source, and inserts a barrier only where one worker would read or overwrite another's work (render-to-texture, uploads, reused buffers); transfers and primitives that read their own frame buffer run on worker 0 alone. In-match: 1 worker 16.0 VBlanks/s, **2-4 workers ~24 VBlanks/s (40%)**, about 65 barriers per frame. Frames, captures (replayed), the menu baseline, pixel counts and savestates are byte-identical to drawing on one thread (`MGO_GS_THREAD=0`). The emulation thread is now the limit (VU1 ~30%, VIF unpack ~9%, EE ~9%, only ~3% waiting for the workers), so more workers don't help; the next speed step is the VU1/VIF path and then an EE/VU recompiler.
- **Emulation-thread pass** (per 120 in-match VBlanks: VU1 126M instructions, VIF1 4.8M unpacked + 11.9M DIRECT qwords, EE 88M instructions): UNPACK fields read with byte loads instead of bit by bit (VIF1 and VIF0), DIRECT qwords go straight to the GIF and UNPACK data is copied in one piece; VU1 upper ops specialised per operand kind/operation and done four lanes at once with SSE2 (same IEEE results: no FMA, MAXPS/MINPS match `a > b ? a : b`), commit and MAC flags with SIMD masks; results in flight (MAC/clip/FSSET, always issue + 4) in an 8-slot ring instead of a queue scanned every instruction (`pending` still loads from older savestates); the earliest kernel alarm is cached. A pre-decoded upper-op cache was tried and gave nothing (an indirect call instead of a jump table), so it was dropped. Measured A/B against the previous build under the same load: about 1.6x (15.0 -> 24.2 VBlanks/s with the user's game running alongside); frames, captures, the menu baseline, savestates and a 1000-VBlank run are identical. Now: VU1 ~33% of the emulation thread, EE side (interpreter, per-instruction interrupt checks, memory) ~35%, GS front end ~12%. Next big steps: a VU1 recompiler, or running VIF1/VU1/GIF on their own thread.
- **VU recompiler** (`vu_jit.cpp`, VU1 and VU0 micro mode; `MGO_VU_JIT=0` interprets): a block runs from its start to a branch or E-bit plus its delay slot (at most 128 pairs) and is translated to x86-64 the first time it runs, with a small built-in encoder (SSE2 only). It keeps the interpreter's model exactly: the upper result is held in a register while the lower op runs and written after it; MAC/clip/FSSET go through the same 8-slot ring and land 4 pairs later (statically known inside the block, so only the first 4 pairs of a block check the ring); Q is read with the same ready check, lazily, only by the ops that read it; FTOI saturation and the inf/NaN clamp match bit for bit. Rare ops (DIV/SQRT, flag tests, XGKICK, EFU, OPMULA/OPMSUB, CLIP) call back into the interpreter with the tick stored first. A delay slot that branches or ends is left to the interpreter. Writes to code memory (MPG, EE writes, state loads) bump a counter, and a block compares its source words again when it changed. In-match: all VU1 instructions run compiled (about 2000 blocks, ~10 pairs per block run); VU1 drops from ~29% to ~12% of the emulation thread; A/B 31.6 -> 35.6 VBlanks/s. Frames, captures, the menu baseline, a 1000-VBlank run (instruction count) and the savestate bytes after it are identical to the interpreter.
- **Drawing is the limit again**: with VU1 compiled the emulation thread waits for queue space ~500 times per frame (~14% of its time). Host->local transfers (~390K pixels per frame of texture uploads, all on worker 0 before) are now split into row bands like draws (every worker follows the IMAGE data and writes its own rows; the page owner is the destination layout, so draws to the same layout need no barrier): +2%, identical output. A bigger queue or more workers (6/8) don't help: the workers spend ~65% of their time in the per-pixel path (`read_pixel`/`write_pixel` swizzling, `put_pixel`, texture sampling, `shade`) and wait at barriers the rest. Next: fast paths in the rasterizer (per-span address stepping instead of per-pixel swizzle, specialised blend/test combinations), then a GPU renderer. `MGO_PROFILE_GS=1` (with `MGO_PROFILE=1`) samples the worker threads instead of the emulation thread.
- Profiler fix: samples are recorded after the thread is resumed (the map allocates, and the paused thread could be holding the heap lock: with compiled code's many distinct addresses this deadlocked). `gs_writes`/`vif_cmds` statistics are plain arrays (a `std::map` lookup per GS register write cost ~5%).
- **Rasterizer pass** (all exact: frames, captures, savestates, pixel counts unchanged). `MGO_GS_STATS=1` times every drawing command on the workers and prints the cost per draw mode (kind, texture/frame/Z formats, tests, blending) in the report, which showed where the time went:
  - Triangles and sprites were only clamped to 0..2047, not to the scissor, so clipped geometry textured every off-screen pixel before `put_pixel` dropped it (31% of drawing time at ~1900 cycles per drawn pixel). Rows outside the scissor are now skipped; on a row the edge sums are still stepped from the bounding-box start, so drawn pixels get bit-identical weights. A worker that owns none of a triangle's rows returns before any per-vertex work.
  - `shade_fast<TexKind>` (picked once per primitive) for a CT32/CT24 frame with Z32/Z24 depth: frame and depth share one swizzle computation (same width, 32-bit layouts differ only by base), scissor and depth test run before texturing (a failing pixel has no effect whatever the alpha test says), texture reads for CT32/CT24/T8/T4 skip the format switch, and a 4-bit CLUT is read once per primitive (only when it isn't in pages the primitive writes). Other formats keep the generic path.
  - Host->local transfers are processed per row segment with the address function of their format instead of `write_pixel`'s switch per pixel, and a whole data command at once (2.5G -> 0.6G cycles).
  - Drawing work per 120 in-match VBlanks: 33.5G -> 18.9G cycles; the emulation thread waited for queue space 56K -> 1.3K times. A/B: 38.9 -> 42.9 VBlanks/s (72%); 32.6 before the recompiler.
  - What's left in drawing is real per-pixel work (about 70% of the pixels inside small triangles fail depth/alpha and still need their weights and depth). Going much further needs a fixed-point/SIMD rasterizer (different rounding, so no longer comparable byte for byte) or a GPU renderer.
  - The emulation thread is the limit again: EE interpreter ~23%, per-instruction interrupt check ~8%, memory ~5%, GS front end (VIF unpack, GIF, vertex kick, `DrawCtx` per primitive, command queue) ~20%, compiled VU code ~13%, waiting for workers ~4%.
- **Emulation-thread overheads** (exact: same instruction counts, frames, savestates):
  - `irq_pending()` ran every instruction (8%). Its inputs only change on device time, register accesses, syscalls, HLE calls and the kernel's entry/exit paths, which bump `Devices::irq_epoch`; the kernel keeps the last answer until the epoch moves. While an IOP packet waits the check is always redone (its receive-buffer pointer is in RAM, which any store can change). The fast path is inline in `ee_step`.
  - Instruction fetch translates the address once (`ptr` + `memcpy`) instead of `ptr` then `read32`.
  - The main loop runs instructions in batches up to the next device step (or a VBlank reached by an idle skip); the per-step debugging options stay inside the batch, everything that depends on VBlanks/window/limits is checked between batches at the same points as before.
  - `DrawCtx` is decoded again only after a register other than vertex data (RGBAQ/ST/UV/XYZ/FOG) is written, not for every primitive; the GS queue reloads the workers' positions only when it looks full.
  - In-match A/B: 43.6 -> 50.1 VBlanks/s (84%). What's left: the EE interpreter itself (decode + per-instruction kernel checks, ~30%), the GS front end (vertex kicks, GIF/VIF parsing, ~15%), compiled VU code ~13%. Next big step: an EE block interpreter/recompiler (checks hoisted to block and device-step boundaries).
- **EE fast loop** (`ee_run`): the first instruction of a device step goes through `ee_step`'s full checks; after a plain instruction those checks would give the same answer while `Devices::irq_epoch` is unchanged and no IOP packet waits, so the following instructions run with only the HLE-hook test, a cached fetch page and the decode switch, until the next device step (16 instructions) or the first event. Same instruction counts, frames, savestates and replays. In-match: ~50 -> 54 VBlanks/s (90%). Profile now: EE ~24% of the emulation thread, GS front end ~28% (`submit` with its fence, `submit_draw`, VIF unpack, vertex kicks, GIF), compiled VU code ~13%, waiting for drawing workers ~8%. Pre-decoded EE blocks were not done: the game loads overlays and IOP DMA writes RAM directly, so every code write would need catching, for an estimated 5-8%.
- **Weak hardware** (the port's goal is making MGO reachable without a modded console, including on low-end PCs). In-match with fewer drawing workers: 1 worker 29 VBlanks/s, 2 workers 43, 3 workers 53, 4 workers 55 (4-core CPUs get 2 by default). With 2 workers they spend ~80% of their time rasterising, so on low core counts the software rasterizer is the limit, not the emulation thread. Exact CPU work there is now down to ~10% steps (this round: commands handed to the workers in groups of 32 instead of a full fence per command; the shading routine instantiated into each pixel loop instead of a call per pixel; drawing work 18.9G -> 17.6G cycles). The decisive step for weak PCs is a GPU renderer (any integrated GPU rasterises this many pixels trivially); the software GS stays as the reference.
- **Vulkan renderer** (`gs_gpu.cpp`, `shaders/gs_raster.comp`; `MGO_GS_GPU=1`, compare mode `=2`). Design: GS local memory stays a 4 MB buffer with the real swizzled layout (as in paraLLEl-GS), so render-to-texture, format reinterpretation and every blend/test mode work without a texture cache. The drawing workers' command stream and hazard barriers are reused: each segment between barriers is binned on the CPU into 8x8 tiles in command order and one compute workgroup per tile walks its list (one invocation per pixel), so per-pixel order holds; 16/8/4-bit formats write with atomics on their own bits. The pixel pipeline mirrors `shade`/`put_pixel`; triangle weights use edge functions relative to a vertex and depth is interpolated in float relative to a vertex, so results are close to the software renderer but not bit-identical. Vulkan is loaded from `vulkan-1.dll` at run time (headers and glslang in `toolchain/`, shaders compiled to SPIR-V at build time).
  - Whole-primitive commands (texture/CLUT pages overlapping their own target): tracked per 64-byte GS column (8x2 pixels in 32-bit formats). One that reads columns it writes samples from a snapshot of exactly those columns (read-before-write within the primitive); others draw in the normal pass. Either way, reading a column written earlier in the open segment, or writing one read in it, starts a new segment, so every primitive sees what came before it. The software renderer instead reads what the same primitive already wrote (raster order), which produced the broken "ONLINE MODE" title bar and dashes in the HUD health bar; the GPU draws both cleanly.
  - Bugs found on the way: a primitive whose draw context was recorded in a segment that then closed pointed at the next segment's contexts (fixed: context index taken after the segment decision); a `getenv` left in the per-primitive path cost 25% of the emulation thread.
  - **REGION_CLAMP / REGION_REPEAT** (CLAMP WMS/WMT 2/3 with MINU/MAXU/MINV/MAXV) were treated as plain clamp in both renderers. MGS3 reads the frame buffer through an 8-bit view with REGION_REPEAT (`(u & MSK) | FIX`) to pick one byte of each pixel (a palette-based channel effect drawn as ~3600 8x2 sprites per frame); the wrong bytes were the **grey dashed overlay seen in matches**. Implemented in both renderers (`Gs::wrap_tex`): the overlay is gone. Emulated instruction counts are unchanged; frames differ only where these modes are used.
  - Checks: the four graphics captures replayed on the GPU against the software renderer: the first frames of each are byte-identical, later in-match frames differ in 2-9% of pixels by small amounts (mean 1-7 levels: float rounding at edges and in interpolation), the menu title bar differs where the GPU is right. Compare mode in a match: 60 of 122 syncs differ, ~1.4% of GS memory words each (colour and depth rounding).
  - Speed (RTX 4060, in-match, headless): ~50-52 VBlanks/s with the GPU busy ~1.2 ms per frame; the emulation thread is the limit (it also bins primitives and tracks columns). Software: 56 with 4 workers, 43 with 2, 29 with 1, so on 4-core CPUs the GPU path is already faster and leaves the other cores free. Reading the displayed buffer back every frame (as the window does) costs more; measured with a PNG written per frame: 39 vs 46 software.
  - Next: playtest in the window; present straight from the GPU (no readback); move binning off the emulation thread; make it the default when a Vulkan device is present; then resolution scaling (supersampled GS memory).
- **Alpha-test fail modes (TEST.AFAIL)** were only half implemented: a failing pixel with FB_ONLY or RGB_ONLY still wrote depth, ZB_ONLY wrote nothing. MGS3 draws its frame downsample (for the blur/glow passes) with ATST = NEVER + FB_ONLY, the usual PS2 way to draw without touching depth, and its ZBUF points at block 0 (Z32): every frame its depth (0) went into the memory of the top 128 rows of the 512-wide frame at block 0 (one of the two display buffers), so that buffer showed a **black band at the top (flickering at 30 fps)**, and the depth those rows got made the scene behind fail the depth test (**the short draw distance / haze**: the far end of an alley vanished). Now: KEEP writes nothing, FB_ONLY the frame only, ZB_ONLY depth only, RGB_ONLY the frame's colour without its alpha (32-bit frames) and no depth, in both renderers. Emulated instruction counts unchanged; the far geometry and the top of the screen now match a PCSX2 reference. Found with two new debugging aids: `MGO_CMD_LOG=file` (every drawing command with its buffers, rectangle, texture, tests and vertices, plus the display registers at each VBlank) and `MGO_WATCH_PIXEL=bp:bw:psm:x:y` (every write to that pixel's word and the command that did it; `MGO_GS_THREAD=0`).
- **Presenting from the GPU** (Vulkan mode in the window): the window used to get every frame read back from GPU memory, unswizzled on the CPU and drawn with GDI. Now a small compute pass (`shaders/gs_display.comp`, sharing `gs_swizzle.glsl` with the rasterizer) turns the displayed DISPFB area into an RGBA image in GPU memory, which is blitted letterboxed (4:3) into a swapchain image and presented, queued after the frame's drawing with no CPU wait (mailbox, else immediate, else FIFO: emulation keeps its own pacing). Falls back to GDI when the queue can't present to the window. Heavy map, 300 VBlanks from a spawn savestate: window 34 VBlanks/s against 37 headless (software in the window: 30 against 35); before, Vulkan in the window lost ~15%. The window now uses Vulkan by default (`Gs::prefer_gpu`); headless runs and replays keep the software renderer.
- **HUD item icons (weapon / item panels) empty: transfer size of PSMT8H/T4HL/T4HH.** The panels draw their icons from a 4-bit texture in the top nibbles of the 24-bit depth buffer (TBP 0x3000, PSMT4HH; the HUD font is the PSMT4HL nibble, copied there from a PSMT4 upload at VBlank 20). Those formats are stored in 32-bit words but transferred host->local as 8 (T8H) / 4 (T4HL/T4HH) bits per pixel; the transfer code used 32, so an icon upload filled only the first eighth of its rows: dumping the PSMT4HH texture from a spawn savestate showed exactly the top 6 of every 48 rows of the icon atlas. Fixed in `trx_bits_per_pixel` (both renderers). The uploads happen while a match loads (none at boot or in the menus), so this can only be confirmed in a live match. (Lobby savestates can't reach a match: host sockets come back as placeholders after loading, creating a game fails with error 1506.)
- **Textures swimming / warping on walls and floors: affine texture mapping.** Both renderers divided S and T by Q at each vertex and interpolated the results linearly across the triangle. The GS interpolates S, T and Q and divides per pixel (perspective correct). On big polygons near the camera (alley walls, the ground) the texture bent along the triangle diagonal and slid as the camera turned; a seam showed where two triangles of one quad met. Now `Gs::tex_stq` hands both renderers S·width, T·height and Q per vertex, and the pixel's texel is their interpolation divided by the interpolated Q. FST (UV) primitives, triangles with equal Q at all three vertices (the same result; all 2D) and mixed-sign Q keep the linear path, so the menus and HUD are pixel-identical. Replay speed unchanged. Sampled texels stay inside the vertices' range for same-sign Q, so the GPU's texture-read tracking needs no change.
- **Software renderer: dashed health bar and title bar (depth precision, not feedback).** The HUD draws its bars as constant-depth quads with ZTST GEQUAL over a background drawn at the same depth. `draw_triangle` interpolated depth as `w0·za + w1·zb + w2·zc` with float weights summing to 1 − ε, so a constant depth came out 1 lower at some pixels, failed GEQUAL and let the background show through in dashes. Now depth is interpolated relative to vertex c's integer depth (`zc + floor(w0·(za−zc) + w1·(zb−zc))`, as the GPU shader already did): exact for constant depth. Software vs Vulkan: the largest per-pixel difference on the in-match, menu and title captures fell from 97–187 to 1–38 (the rest is float rounding). Found with `MGO_WATCH_PIXEL` on a dash pixel: the bar's fill triangle never wrote it.
- **Triangle coverage: exact top-left rule in both renderers.** Coverage used the rounded float weights, so a pixel centre exactly on an edge shared by two triangles could be drawn by both or neither. With 12.4 coordinates and pixel centres the edge values are exact (double on the CPU, 64-bit integers in the shader); a pixel on an edge now belongs to the triangle for which it is a left or top edge. About 100 pixels per in-match frame change on Vulkan; no speed cost.
- (Tried and dropped: a per-primitive texture snapshot in the software renderer, mirroring the GPU's self-read rule. It changed one pixel per frame by 1–2 levels and cost ~4%: the ~3,600 channel-effect sprites per frame each read exactly the pixels they write, so reading in place is equivalent. The texture-read rectangle code it needed is now shared: `Gs::tex_read_rect`, used by the GPU path.)
- **Vulkan: GPU feeding moved off the emulation thread.** On the heavy map the emulation thread spent ~10% blocked in fence waits (`ZwWaitForMultipleObjects`), ~15% in the NVIDIA driver and ~8% in segment building (`close_segment`, binning). In Vulkan mode one GS worker now drains the command ring into `gs_gpu_push` (the software renderer's ring and worker loop, with one worker). Everything else that touches the GPU state (sync, display readback, present, state load, the report) first waits until the worker has caught up (`Gs::gpu_drain`), so presenting stays on the window's thread. Heavy map, headless, Vulkan: **35 → 44.6 VBlanks/s**, same instruction count and identical final frame; window runs present the same frames. `MGO_GS_THREAD=0` keeps the old single-thread path.
- **VIF UNPACK and IMAGE staging (emulation thread).** Profiled on a wide city view (`state_001_017761`, Vulkan): `vif_unpack_flush` was ~9% of the emulation thread (a fully general per-element loop: lambdas, mask and mode checks per component) and `vector::insert` ~4% (every 16-byte IMAGE qword appended to `trx_stage` through an out-of-line insert; ~20 million per 240 VBlanks here). Now: a templated fast path per format for unmasked UNPACKs in mode 0/1 with WL <= CL (the common case), unpacking straight from the DMA data when the whole payload is in hand (no copy into `vif_buf`); IMAGE qwords go into a fixed 64 KB buffer with a plain copy. Identical frames and instruction counts; both items gone from the profile. What's left on the emulation thread: the EE interpreter (~30%: `execute`, `ee_run`, `ee_step`), VU1 recompiled code (~20%), GIF/vertex/command setup (~10%).
- **EE block cache and x86 recompiler: exact, but not faster yet (opt-in, `MGO_EE_BLOCKS=1`).** `interp.cpp` now has (1) a block cache: straight-line runs to a branch plus its delay slot, decoded once, entered at any instruction (a cover table), checked against memory on every entry (kept words; catches runtime-loaded or patched code with no invalidation plumbing), stopping exactly at the budget (also between a branch and its slot, leaving it pending), after hardware accesses that change the interrupt epoch, after interpreted instructions that change pc, and after stores into the block; (2) an x86-64 backend (`compile`, shared encoder now in `x64_asm.h`): inline integer ALU and branches, one C++ helper per load/store kind, compiled after 8 runs. Both give **identical instruction counts and frames**, but are slower than `execute()`: the main loop gives `ee_run` at most 16 instructions (devices advance every 16), so a run averages < 8 instructions and pays lookup, validation and call overhead each time; and the generated code (~800 bytes per block, ~10 MB) evicts VU1's code and data (VU1's share of samples rose 23% → 27%). Measured with an experimental `MGO_TICK=N` (device tick length; 16 = the exact default): interpreter 43.3 / 47.6 / 50.9 VBlanks/s at 16 / 64 / 256, recompiler 36.9 / 44.0 / 46.3 (grass-field state `state_001_008282`, Vulkan). To pay off, the recompiler needs: one budget check per block, shared exit stubs, inline RAM fast paths for loads/stores, register caching, page-protection invalidation instead of a compare per entry; and the device tick decoupled from 16 instructions (run to the next device event), which changes timing (no longer instruction-for-instruction identical to today's runs) and needs its own validation.
- **Menu frames missing; text and textures blocky (lines, TEX1 filtering).** Compared with PCSX2, the online menus lacked the outline around every option, the dividers and the left rule, and the font was blocky. (1) GS **lines** (PRIM 1, line strip 2) were assembled but never drawn. Now each line is a one-pixel-wide quad (two triangles, offset one pixel across the major axis): with pixel centres and the top-left rule it covers the pixels a rounded line walk would, end pixel excluded, so line-strip corners are drawn once; flat lines take the second vertex's colour. Both renderers draw them with no new primitive kind (the menu capture: +45 lines; the in-match captures several hundred). (2) **TEX1** was ignored: both renderers always took the nearest texel. Now the filter is chosen per primitive (LOD taken as K: LOD <= 0 uses MMAG, else MMIN 1/4/5 = bilinear within the base level), and bilinear is the GS's: sample at (u − ½, v − ½), 4-bit weights, integer blend of four CLUT-decoded texels; the GPU's texture-read rectangle widens by a texel. The text, the menu background, the sky and the world textures now match the PCSX2 reference much more closely. Software vs Vulkan: largest difference 1–4 levels on the menu and match captures. Speed: Vulkan unchanged; software −17% in matches (four texels per filtered pixel; the per-format fast paths do it), and `MGO_TEX_FILTER=0` restores nearest sampling and the old speed for weak PCs.
- **Grass-heavy scenes (`state_001_003179`, `state_002_010756`: ~39 / ~37 VBlanks/s).** About 38,000 primitives per frame (3x the old heavy map) and ~490 GPU segments per frame. The GPU worker idles ~2/3 of the time; the emulation thread is the limit: VU1 ~36% (recompiled code 30%), EE ~25%, GS front end (`vertex_kick`, `gif_qword`, `submit_draw`, `submit`) ~14%. Two exact changes, small gains: draw commands are built in their ring slot (one copy of the ~250-byte context instead of zero-fill + copy + move; ~1%), and **MAC flag elimination** in the VU1 recompiler (~1-2%): a dry run of each block marks pairs that may observe MAC / status (FS*/FM* lower ops, upper helpers other than CLIP, landings of FSSET or helper results, the first 4 pairs' landings of earlier results; DIV, CLIP and FCAND don't count, see `Vu1::exec_lower`), and an FMAC result whose MAC and status bits are overwritten by a newer landing inside the block before any observer only ORs its sticky zero/sign bits into status instead of being pushed and landed 4 pairs later. Savestates after 240 VBlanks are byte-identical with and without it. **Profiling generated code:** with `MGO_PROFILE`, the VU1 recompiler now writes `<out>.vumap` (code range, first pc, pairs and microcode words per block) and `<out>.vucode` (the code), so samples in generated code can be assigned to blocks (scratch script) and disassembled. In grass one block (pc 0x05D8, 22 pairs: the vertex transform, mula/madda/maddz/maddw chains, DIV, CLIP, FCAND) takes ~13% of the emulation thread at ~265 bytes of x86 per pair. (I first took it for latency through memory-resident registers; see the next item.)
- **VU1 register cache, and the real cost: x86 denormals.** The VU1 recompiler now keeps VF0-VF31 and ACC in xmm6-xmm15 within a block (loaded on first use, LRU eviction, masked writes as register blends; written back at eviction, before helpers that read VU registers and at block exit; dropped after helpers that may write them; the prologue saves only the xmm registers the dry run saw used). Byte-identical savestates; the hot block shrank 5,831 -> 5,194 bytes, but speed barely moved. Per-instruction sample attribution then showed 40% of that block's samples on one `mulps`: **denormal operands**, which cost x86 a microcode assist (~100+ cycles) per operation. The EE FPU and the VUs have no denormals (they read and produce zero), so the emulation thread now runs with **FTZ + DAZ** (`main.cpp`; `MGO_FPU_DENORMALS=1` keeps the old x86 behaviour; `MGO_FPU_CHOP` still also switches to round-toward-zero). Grass 1: 39 -> 43 VBlanks/s, grass 2: 36 -> 37.8, grass field: 47 -> 50.5. This changes results where a denormal used to survive: boot to the menu is identical (instruction count too), the grass and field states and a 1,000-VBlank match run end on identical frames, with instruction counts differing by a few thousand in billions (grass 2: +2,520; old match state: +10,500).
- **Distance too bright (High Ice and every outdoor map): GS fog is not implemented.** Compared with PCSX2, distant trees and vehicles at night are far brighter in our build (High Ice, `state_001_003229` vs the user's PCSX2 screenshot). Not caused by the speed work: FTZ and the VU1 register cache give identical frames there. The report now counts primitives with PRIM.FGE: High Ice 613,884 of 731,367 primitives in 30 VBlanks, the grass maps similar, all with **FOGCOL = 000000**. The GS blends fogged pixels as `C = (F * C + (255 - F) * FOGCOL) >> 8`, with F per vertex (XYZF2/XYZF3 bits 56-63, or the FOG register) interpolated across the primitive and applied after texturing, before alpha blending. Both renderers skip it (`gs_mem.cpp`: "No fog or dithering yet"), so fogged geometry is drawn at full brightness. To do: carry F per vertex, interpolate it like colour, apply it in both renderers.
- **Device ticks batched, exactly (`MGO_BATCH`, default 1024).** The main loop used to give the EE 16 instructions at a time (devices advance every 16) and go round the outer loop each time. Now device time still advances in exact 16-instruction ticks, but lazily (`Devices::sync`, keeping `tick_steps`): the EE runs up to the tick boundary where the next *time-driven* change would be raised (an enabled timer interrupt, VBlank start / end, a kernel alarm; `Devices::cycles_to_next_event`, `Kernel::cycles_to_next_alarm`), capped at the batch length. Everything that can observe or change device state syncs first (hardware register reads / writes, syscalls, `ee_step`'s kernel / HLE / interrupt paths), and after anything that bumps the interrupt epoch `ee_run` finishes only the current tick (the next event may have changed). Same instruction counts and frames on the grass, field and boot runs; savestates equal except uninitialised struct padding (raw POD writes: e.g. the 3 bytes after `Cpu::branch_pending`, which also differ between two identical runs). Grass 1: 42.6 -> 49.5 VBlanks/s, grass 2: 37.8 -> 45.8, grass field: 50 -> 60.3 (full speed). `MGO_BATCH=16` is the old loop. (Replaces the inexact `MGO_TICK` experiment.)
- **Cold boots weren't reproducible: the PS2 clock follows the host's.** Two identical boots could end at different instruction counts: the game reads the RTC at boot (it seeds a shuffle) and `jsifman` / `mc` take it from `time()`. `MGO_CLOCK=<unix seconds>` pins it (`host_time()` in `emu.h`); use it for any boot-based comparison.
- **Screen freezing in the window (Vulkan): device lost, from write-combined upload data.** Reported right after spawning (and entering a tunnel on City Under Siege): the window kept showing one frame while the game ran on. The Vulkan device had been lost (`VK_ERROR_DEVICE_LOST`, -4); submits and fence waits didn't check results, so every later submit failed silently and presents showed the last image (GPU time over 600 VBlanks: 25 ms instead of ~3.5 s). Only window + GPU worker thread: headless never, `MGO_GS_THREAD=0` never; batching made it near-certain, and the old 16-step loop lost the device too (once in 3 runs), so it dates from the GPU worker thread. Cause: the upload rings are device-local host-visible (BAR) memory, which the CPU writes write-combined; the GPU worker copies a segment there and signals progress with a plain release store, which doesn't drain the core's WC buffers. In the window the emulation thread then presents, and `present()` closes and submits the worker's pending segments, so the GPU could read a half-written segment. Fix: `_mm_sfence()` after each segment's upload (`close_segment`). Failed submits and fence waits are now reported (`[gpu] ... failed: VkResult ... (device lost: nothing is drawn after this)`, with the frame).
- **EE recompiler on by default.** With device ticks batched, `ee_run` gets up to 1,024 instructions instead of <= 16, which removed the main reason the recompiler lost. Two further changes: compiled code runs only when the rest of the block fits the budget (the per-instruction budget checks and their stubs are gone; partial runs at batch ends use the block runner), and loads/stores of plain RAM (address < 32 MB - 16) are inline through a RAM base in rbp, with the self-modifying-code check for stores inline too (mirrors, scratchpad and hardware still go through the helpers). EE time on grass fell from ~33% of the emulation thread to ~19% (generated code 5.7%, dispatch 8.3%, interpreted instructions ~5%); overall +3-9% (VU1 ~30% and the GS front end ~17% now dominate). Same instruction counts and frames on a pinned-clock boot and three match states; savestates equal except struct padding and `Cpu::branch_target` (written by the interpreter on every taken branch, by compiled code only when it stops between a branch and its slot; read only while a branch is pending). `MGO_EE_BLOCKS=0` = plain interpreter.
- **Fewer interpreter fallbacks (EE and VU1), and the CRT's memcmp.** Counting what compiled code still handed back to the interpreters (temporary histograms) found cheap, frequent cases:
  - **EE `nop`:** ALU ops writing r0 (NOP is `sll r0, r0, 0`) decoded as interpreter calls, and a branch whose delay slot was one became an interpreter call too, which ends the block. They are no-ops now. Also compiled: **LQC2/SQC2** (inline RAM fast path into VU0's registers), **COP1** (ADD/SUB/MUL/MAX/MIN/ABS/MOV/NEG, the ADDA/MADD family, C.F/EQ/LT/LE, CVT.S.W, MFC1/MTC1 as scalar SSE in `exec_cop1`'s order under the same MXCSR; **BC1** as a compiled branch). Still interpreted: VU0 macro ops (~9M per 240 grass VBlanks), LDL/LDR/SDL/SDR, MULT, DIV.S/SQRT.S.
  - **VU1:** FCAND (18M per 240 VBlanks) and DIV (17.7M) went through `exec_lower`. Now compiled: the flag ops (FCEQ/FCSET/FCAND/FCOR/FCGET; FSEQ/FSAND/FSOR and FMEQ/FMAND/FMOR, which still count as MAC observers), DIV (`safe_div` with the same Q pipeline: a pending Q becomes visible, the new one at tick + 7), CLIP (packed compares and a 64-entry bit table, pushed into the result ring), clip landings, and OPMULA/OPMSUB (shuffles plus the normal clamp and MAC path).
  - **VIF:** DMA handed VIF1/VIF0 one qword at a time, so UNPACKs never took the in-place path and assembled their data through a byte vector (~5%). DMA now passes whole contiguous runs (up to the RAM or scratchpad wrap).
  - **memcmp:** `MGO_PROFILE` now names the module of samples outside the executable (`<out>`: `module+offset`) and the EE recompiler writes `<out>.eemap`. That showed 8.8% of the emulation thread in ucrtbase's `memcmp` (the CRT is a DLL here): the EE block check on every entry. It's an inline word compare now (as is the per-primitive buffer key in `submit_draw`); net ~2%. Removing the per-entry check needs write tracking for every path that writes EE RAM.
  - Tried and dropped: skipping the draw-context copy into the GS ring when unchanged made no measurable difference.
  - **Second round:**
    - **VU0 macro ops:** `fmac_flags` is now SSE2, four lanes at once, with the same tests (its compares run under the same MXCSR, so DAZ / `MGO_FPU_DENORMALS=1` behave as before). Compiled EE code calls `exec_cop2` directly for CO ops and QMFC2/CFC2/QMTC2 (CTC2 and BC2 stay interpreted). +1-3%.
    - **VU1 code:** the inf/NaN clamp is an integer compare-and-subtract on the magnitude bits (7 instructions instead of 10, same bits); the sticky status bits of dead MAC results and the status update of MAC landings come from two 256-entry tables instead of setcc chains. +2-4%.
    - **VU1 trampoline:** blocks no longer have their own prologue and epilogue. One generated trampoline per VU saves registers once, runs blocks one after another (map lookup, code generation and interpreted-block checks in x86, the 1M-step guard before each block as `Vu1::run` does), and returns to C++ only for a missing / stale / interpreted block, the E-bit end or the step limit. Each block counts itself (steps, instructions, jit_pairs, runs). +3-5%.
    - **EE scratchpad:** loads/stores at 0x70000000-0x70003FEF are inline (through r9/r10) instead of through the helper. About neutral, kept.
    - **Tried and dropped:** (1) skipping the per-entry code check after a block was checked once in a pass (the EE fast loop only ends a pass when something outside the CPU may run; CPU stores into code pages and interpreted stores reset it): correct, but no measurable gain, since the compare was not the cost. (2) Linking compiled EE blocks (a fixed exit jumps straight into the next compiled, already checked block): dispatched runs halved (30M -> 15M per 240 VBlanks), but the link stubs cost as much as the dispatch did (`ee_run` 11.7% -> 9.0%, generated EE code 7.2% -> 9.1%, code 6.6 -> 10.9 MB); the cost is memory latency on the block records, not instruction count. (3) A smaller GS command ring (1024 / 2048 slots instead of 8192, to stay in L2): much slower (~780K waits for queue space), since the GPU worker drains in bursts.
  - **False sharing with the GPU worker:** the worker incremented `Gs::triangles_drawn` / `sprites_drawn` (and transfer counters) per primitive, on the same cache line as `Gs::threaded` and `fog_prims`, which the emulation thread touches per primitive; the hottest single instruction in the profile was the `fog_prims` increment. The worker now counts in its own renderer object and `gs_sync` adds the totals (same report). +1-4%. (Moving the counters onto their own cache line with `alignas(64)` instead was 5-8% *slower*: it shifts the rest of `Gs`; not chased.)
  - **GS front end, what's left:** ~23% of the emulation thread in grass (`submit_draw`, `gif_qword`, `vertex_kick`, `gs_write`), spread over many small copies with no hot spot; the next real gain needs a different command protocol (vertex strips with a shared context instead of one ~450-byte command per triangle), which touches the software renderer and capture replay too.
  - **Result:** same instruction counts and frames on a pinned-clock boot (2,400 VBlanks) and four match states; savestates after 200 VBlanks differ only in `Cpu::branch_target` (the CPU's and the copies in saved thread contexts). Under outside load, alternating A/B against the previous commit: grass 1 37-38 -> 50, grass 2 31 -> 40-43, field 48-61 -> 68-73, city 71-76 -> 87-92, High Ice 45-56 -> 62-64 VBlanks/s. After the second round (again under some outside load, A/B/C against the previous commit / first round / now): grass 1 35-37 / 47-51 / 55-59, grass 2 30-32 / 38-43 / 47-50, field 50-51 / 69-70 / 79-82, city 71-75 / 90-91 / 98-100, High Ice 47-48 / 68 / 78-79 VBlanks/s; savestates against the previous commit still differ only in `Cpu::branch_target`, and a city run with `MGO_FPU_DENORMALS=1` ends on the same instruction count and frame. Profile after the first round (grass): compiled VU1 code ~26%, GS front end (`submit_draw`, `gif_qword`, `vertex_kick`, `gs_write`) ~17%, EE dispatch ~8-12% (block lookup and check), compiled EE code ~6-7%, VU0 macro ops ~4%.

**Next:** the match itself (rendering details, speed).

## Sound

**Plan: a native driver** (not an IOP + SPU2 emulation): read the EE's command ring, load the banks from the disc, play their sequences with our own sampler/mixer through Windows audio. Cheaper per frame than emulating the IOP and SPU2, which matters for the weak-hardware goal.

**The driver and how to read it.** `MODULES/MODNCD.IPK` is a package of 20 IOP modules, decrypted and loaded by `PLD.IRX` (format in `tools/ipk_unpack.py`: per module a 16-byte header {size, string offset, string length, 0} and the IRX, XOR-ed word by word with a key that starts at `0x7E8A6B4C` for every module and adds `0xA84E6B2E` per word; PLD fetches it from EE memory with `sceSifGetOtherData`). `python tools/ipk_unpack.py disc/modules/MODNCD.IPK --out disc/modules/MODNCD` gives sio2man, sio2d, dbcman, ds2u_d, mc2_d, **jsifman**, libsd, usbd, lgaud, usbkb, cdbios, **sdlib**, **sddrv_mn** (the sound driver, 197 KB, no symbols; strings `vagst.c`, `mtast.c`, `%05x.psq`), ent_devm, netcnf, netcnfif, eenetctl, ent_cnfc, ent_smap, ent_ppp. The modules are game code: they stay under git-ignored `disc/`.

**Commands seen** (`MGO_SND_LOG=file` logs every ring entry with its VBlank; `cmd >> 24` is the command):
- `0x4C` load a bank: low byte 2, `a` = **absolute disc sector**, `c` = destination slot (`0x400000` menu, `0x600000` rule stage, `0x800000` map; the map's section is also loaded into `0xA00000`). The sector is the stage's raw section `7F000010` inside `STAGE_N.DAT` (menu: `ntmenu2` + 1,304 sectors; match: the rule stage's and the map's). Before each load the EE sends `CC000003`, `91000003`, `4A000003` (status queries) and `0400000E`; after it, it polls `0x4D`.
- `0x43` play a sound effect: low 11-12 bits = effect ID (e.g. `0x066`-`0x068` punches, `0x090`-`0x095` gun, `0x364`-`0x368` footsteps on this map, `0x3BA`), bits 12-23 extra parameters not yet understood (`0x000`, `0x020`, `0x0C2`-`0x0C4` ...; the punch sends the ID twice, once plain and once with `0x0C3`), `a` = probably distance << 8 | pan (`0x80` = centre), `c` = a running serial number (a handle).
- `0x08` every two frames in a match (`a` = `0x78000`; `0x80000` in the menu), `0xD9` every frame on some maps (`a` = `0xFFA80`, `0xFFB80`, `0x3B80`, ...), `0x53000001` repeatedly in the menu, `0x07` / `0x06` around mode changes: meaning still to find.

**Banks** (`tools/snd_bank.py`): a stage's `7F000010` holds one or more `IPSQ` banks back to back (8-byte aligned). Rule stages and `ntmenu2` have three: IDs 0-58 (shared: menu / mode sounds), **100-595** (characters and weapons: punches, guns), and a third (175-639 in the sneak rules, 1725-1728 in the menu); maps have one, IDs 800-1732. Chunks: `IPSQ` header {0x38, offset of the sample chunk, sample bytes, flag (0, 0xFFFF, 0xFFFE, 1)}; `IWAV` 16-byte waves {u16 ADSR1, u16 ADSR2 (SPU2 format, e.g. 00FF / 1FC3), u32 offset into the samples, u16 rate (44,100), u16 length (blocks - 7), u8, u8 volume, u8 pan, u8}; `IA3P` (0x400 bytes, zeros so far); `TPAT` = **the instruments this bank provides**, 4-byte entries {patch, bank select x 2, 1, program x 2}: sequences pick instruments by bank select (CC32) and program from **any** loaded bank (a map's sequences use bank 8 -> its own patches, the shared bank's use bank 1 -> the character / weapon bank's, the mode bank's use 1 and 5). Over menu + rule + map, 99.5% of all notes resolve this way (27.8% if the values are read undoubled; the first version used program = patch index in the sequence's own bank, which played wrong samples: an AK firing the XM16E1 effect, grass steps knocking on wood); `IPAT` 16-byte patches {u16 wave, volume 0x7F, pan 0x40, root key 60, ...}; `TSEQ` = 2,048 x u32: effect ID -> flags << 24 | offset of its sequence in `ISEQ` (0x00FFFFFF = none); `ISEQ`: per sequence a 16-byte header (byte 1 = priority?, byte 2 = volume) and a **standard MIDI file**; `BVAG`/`TERM`/`BPVG`: the PS-ADPCM sample data (decodes cleanly: each wave ends on its end-flag block).

**MIDI use** (8,304 sequences over all extracted stages): types 0 and 1 (up to 11 tracks), 480/960/48 ticks per quarter, tempo meta; note on/off, program change (with CC32 = bank 8), pitch bend + RPN 0 (bend range), CC 1, 5/65/84 (portamento), 7, 10, 11, 91 (reverb send), 120/121; Konami-specific CC 30 and 62 (always paired: loop start/end?) and 102-109, plus SysEx (7,326). The exact meaning of those, the envelope rates and the pitch table come from `sddrv_mn.irx`.

**Implemented (first version, `runtime/src/snd.*`):** `0x4C` loads the bank chain at the given sector (from the ISO) into its slot; `0x43` looks the ID up in the map, rule and menu slots (within a slot's chain the later bank wins: banks 2 and 3 of the rule stages share nine IDs, `0x240`-`0x247` and `0x253`, with different sequences) and starts its MIDI sequence: note on/off, (bank select, program) -> instrument registry (`TPAT` of every loaded bank; menu, then rule, then map slot, later ones win; an unknown instrument stays silent) -> patch -> wave, tempo, CC 7/10/11, pitch bend with RPN range, CC 120/121; voices decode PS-ADPCM (loop / end flags) with linear interpolation and the SPU ADSR from the wave's ADSR1/2 (rates as the PS1/PS2 SPU computes them), 48 voices, stereo float mix with a soft limiter. Output: WASAPI shared mode on its own thread in the window (`--no-sound` / `MGO_SOUND=0` turn it off); `MGO_SND_WAV=file` renders 1/60 s per VBlank into a WAV instead (headless, deterministic; how the levels above were checked). Headless runs without either create no driver and are unchanged. Savestates now end with an optional `SND1` block (the {sector, slot} list) that older states don't have; for those, `Iop::snd_restore` takes the latest `0x4C` per slot still in the ring, the map's sound section from stream slot 2's last sector (`S + 0x60`; checked to start with `IPSQ`), and with no rule bank known the menu's (`ntmenu2`, found through the `STAGE_N.DAT` table of contents), whose first two banks match every rule stage's. In the city state with scripted input: 24 effects (shared, weapon and map footstep banks), none missing.
- Stream buffers: the EE reads `BGM_2.DAT` (music) and `VOX_2.DAT` (VAG streams) into its own memory (around `0x01F20000`-`0x01F80000`) and hands the driver their addresses (see Streams below).

**From the driver itself** (`sddrv_mn.irx` decompiled locally with Ghidra: patch the IRX's ELF type to 2 so its single LOAD segment maps at 0, processor `MIPS:LE:32:default`; functions reached only through data tables have to be created by hand; the output stays under `disc/`), now in `snd.cpp`:
- The EE ring's commands go into an internal queue: `0x43` play, `0x44` stop (matched by serial `c`, else by ID + key), `0x46` set a running effect's pitch (signed 14 bits in `a`), `0x4A`-`0x4E` / `0x51`-`0x54` settings and loads, and **every other command updates running effects** (same matching; new pan / distance from `a`). In `0x43`: ID = `cmd & 0xFFF`, key = bits 12-23, `a` bits 0-6 pan angle, bits 7-13 distance (doubled, signed: negative = behind, pan turned a quarter), bits 14-20 and 21-27 two more 7-bit values (the latter a range for distance fading on some channels).
- Volume: a 7-bit value = velocity x CC7 x CC11 x sequence header byte 2 (>> 21), x (127 - distance) / 127 (plus a random part some effects add), then **through `sdlib`'s curves** (export 17): about quadratic ((v / 127)^2 of 16383) at trim 0; a trim (`a` bits 14-20 + header byte 7 + a per-track value, signed 7-bit each, summed, x2 if negative / x4 if positive, clamped to -128..255) blends towards a much steeper curve (~(v / 127)^9) when negative and towards a straight line when positive. The first versions used the 7-bit value linearly, so quiet effects (stance changes, grass, footsteps) came out about twice as loud as in the game. Modelled with formulas, not the tables.
- Pan: effect angle `a` bits 0-6 (+0x20 when the distance is negative = behind) x 16, plus the channel's offset from CC10 and Konami function 0x880 through the driver's table at 0x28A44 (CC10 alone spans about +-30 degrees), in a 1024-step turn: 64 x 16 = straight ahead. Two modes, picked by EE command `0x04` sub 4 / 5 (the game sends `04000005` then `04000004` at boot: the surround setting): **stereo** folds the angle to a position 0-127 (front 64, right 127, behind back to the middle) and takes sdlib's pan law (left = law[p], right = law[127 - p]); **surround** indexes the table at 0x28280 (512 {left, right} steps for the right half-turn, mirrored for the left), much steeper near the front (16 steps off centre = 2.6 dB) and phase-inverting one side behind (Pro Logic style); sub 4 also sends `0x4A` 4, which keeps the signs (SPU volume bit 14 = inverted). With surround the port's knocks are +5.3 dB left (PCSX2 +5.4, stereo mode gave +1.3) and their spectral distance went 1.33 / 1.25 / 2.76 -> 1.23 / 1.19 / 2.73 dB. Your own footsteps alternate between angles 0x3F and 0x01. Volume: sdlib's curve tables (export 17) with the trim; sequences with no range (`a` bits 21-27 = 0) also get the pan-law gain of the channel's more extreme of CC10 / 0x880.
- Instances (`FUN_00008958`-style rules, as implemented): sequence header byte 0 = class, byte 1 = priority (signed), byte 6 = instance limit (0 = 1). Class 0: at the limit, the oldest running instance of the same effect ID is replaced. Other classes: counted per class + key; at the limit the lowest-priority (then oldest) one is replaced, and a new effect with a lower priority than all of them doesn't play. This is how a looping effect such as the flamethrower ends: the game plays its end sound with the same class and key (before, the loop never stopped). Punches send the same ID twice (plain, then with key `0x0C3`): with a limit of 1 the second replaces the first.
- From a session log (`MGO_SND_LOG`; knocking 3x each on metal, concrete, dirt, then a pickup): the game picks the effect by surface (`0x3CD` metal, `0x3CF` concrete, `0x3D9` dirt, each after `0x092`, the hand); a pickup sends `0x1F8` (key `0x020`) and `0x003` (key `0x2CD`). Three driver rules were missing:
  - **Waves with offset bit 31** (672 of 4,560; e.g. the mode bank's) are offsets into the bank's **`BVAG` chunk** (before `TERM`/`BPVG`; empty in maps), which the driver keeps in IOP memory and streams through 10 small channels (`vagst.c`). They decode cleanly there (8 silent lead-in blocks, blocks = length + 7); they were silent before (half the pickup sound).
  - **Sample start offset**: a channel field in 16-byte blocks (Konami functions `0x680` / `0x681`: low / high 7 bits), set to 8 by a program change, which skips the 8 silent blocks every wave begins with; dirt sets it to 136, i.e. 128 blocks into a longer sample. A program change also resets the envelope overrides.
  - **Programs no bank provides** don't stay silent: 0-5 play the driver's built-in waveform of that number, 6-126 built-in waveform 0, 127 the SPU noise generator (clock = note & 0x3F) (checked in the disassembly, `0xAD60`: `prog - 6 < 121`; the decompiler's pointer typing had suggested 0-2 / 3-123 / 124-126 silent); pitch from centre note 93 + 12/128 at 48 kHz, envelope 07FF / DFC3 with the channel's overrides. The six built-in waveforms (one-block loops: square-like duty variants, a triangle-like and a smoother one) are 0x80 bytes the driver puts at SPU RAM 0x5020; the runtime reads them at run time from the disc's `MODNCD.IPK` (decrypted as PLD does; `sddrv_mn.irx` image offset 0x28188, checked by their loop flags). Concrete's second track (bank 8 program 74, not in any bank) is such a waveform.
  - Registry entries are really {first patch (9 bits), patch count (9 bits)} with each patch's key range at bytes 6-7 (all 0-127, counts all 1 in this game, so the first version's reading gives the same instruments).
  - `MGO_SND_INJECT="VBLANK:CMD:A:C,..."` sends extra commands at given VBlanks (hex), to test effects from a log without playing.
- Instruments: the driver keeps one directory keyed by `(bank select << 7) + program` for all loaded banks (the same table as the effect directory, other bits), latest registration wins. Each entry is {slot, `TPAT` index}, and **it is never cleared** when a bank replaces another of its type (only at driver start): a key only the old bank had keeps its index, which then picks the new bank's instrument at that index. Slots by header type: 0-3 -> 0-3, `0xFFFE` -> 4, `0xFFFF` -> 5 (from the loader's switch on the header's signed type). Over menu -> rule -> map this moves four keys (bank 14 programs 57-60, from the menu's map-type bank, to the map's first four instruments); `snd.cpp` now does the same. No key splits (every `TPAT` count is 1, `IA3P` all zero). The `TSEQ` flag bytes (`0x08`, `0x0B`, grouped by four in maps) aren't read by the driver's effect path.
- `0x53` stops effects by group mask (`a & 0x7F`, 0 = all; the menu sends `53000001` repeatedly); only the "all" case is done (an effect's group isn't known yet).
- `0x4C`'s `c` is only a request tag (it grows during a session: `0x400000`, `0x600000`, ... `0x2600000`); **a bank goes to the slot of its type** (`IPSQ` header word 3), and an ID directory points each effect ID at the most recently loaded bank that has it (the first version keyed slots by `c`, so after a few rounds stale banks could win: wrong wall-knock sounds).
- Pitch: the Sony library's note-to-pitch for (patch root key, patch fine = the byte after it, note) x wave rate / 48,000 (the same as the first version's).
- The voice envelope is (wave ADSR & the channel's keep-mask) | the channel's overrides.
- Konami controllers: CC30 / CC62 select a function number (`(CC30 << 7) + CC62`), CC102-117 call number + (CC - 102) with the value (CC31 the number itself). Used by the sequences: `0x500`-`0x507` **envelope overrides** (attack rate / mode, decay, sustain level, sustain rate, sustain mode, release rate / mode; rates stored inverted, in SPU register layout: the reason effects were cut off or had no tail), `0x3200` / `0x3280` **loop start / end** (4-deep stack per track; end value = extra repeats, 0 = forever), `0x400` changes the key of the channel's sounding notes (with portamento, below), `0x680`/`0x681` sample start, `0x15` / `0x1A` vibrato rate / delay (as CC21 / CC26), `0x802`, `0x880` (sequence / channel values, not yet used). Not used by any sequence on the disc: `0x0`-`0x3` (a pitch sweep in sequence ticks), `0x180` (track jumps), `0x300` (track transpose), `0x380`-`0x382` (volume / pan offsets), `0x800`/`0x801`, `0x1000`; `0x508` and `0x686` appear but aren't in the driver's table (no-ops). RPN data comes through **CC38**, not CC6 (RPN 0 bend range: 3, 4 and 6 are used). CC 120 / 123 stop the channel's voices; CC121 resets controllers and the overrides.
- **Checked against a PCSX2 recording** (the user recorded the same knocks and pickup in PCSX2 and in the port; `pcsx2_ref.wav` / `port_sound.wav` under `disc/`, compared with per-10 ms band spectra after aligning onsets, and effects rendered offline with a small harness linking `snd.cpp` + `iso.cpp` that loads the session's banks and plays commands into a WAV). Three driver rules were wrong or missing:
  - **Decay**: the SPU decay phase's shift is the 4-bit decay rate itself (step -8, exponential); the envelope used rate x 4, so a decay to the sustain level practically never happened and every sound with a sustain level below max stayed at full volume (the pickup's rising tone, dirt's thump ~10 dB too loud, and likely the stance / grass sounds reported louder than usual).
  - **The driver ticks at 100 Hz** (every 10 ms of the IOP clock, `sdlib` export 23 = milliseconds): portamento and vibrato step per tick; glides were timed in 1/60 s. Portamento as the driver: with CC65 on, a time (CC5) and a last key, a note (or `0x400`) starts (last key - key) semitones away (in 1/128 semitone) and steps 1/time of that per tick, the last step landing exactly; **every note and `0x400` set the channel's last key** (CC84 sets it directly; a reset sets -1). The pickup (`0x003`): an octave drop 62 -> 50 in 6 ticks, an 11 kHz blip from the second channel's bend, then a quiet rise 50 -> 84 in 40 ticks under a decaying envelope; now within a few Hz of PCSX2 at every 20 ms step (before: a loud rise to ~10 kHz over 0.6 s, the "high pitch").
  - **Vibrato**: CC1 depth (signed), CC21 rate (phase += rate + 1 per tick, default 0x10), CC26 delay in ticks; a 16-step upward-only triangle (0..127) x depth >> 6 in 1/128 semitone (unshifted for the noise generator, whose clock follows the pitch's key). Used by three sequences.
  - **The instrument key is fixed at the program change**: program + header int16 (bytes 4-5) + CC32 x 128, stored in the channel; a CC32 after it changes nothing until the next program change. The roll (`0x09A`, sent with `0x099`, `0x3B6`, `0x3BA`, `0x094`) selects bank 1 program 47 and then sets CC32 to 7: reading CC32 at note-on gave bank 7 program 47, which no bank has, so it played built-in waveform 0, a 305 Hz square for 0.4 s (the "NES" hum, from a second recording). Only `0x07B` and `0x09A` on the disc do this.
  - Mean band-level difference from PCSX2 over each event (150 ms, 400 ms for the pickup): metal 3.8 -> 1.4 dB, concrete 13.1 -> 1.3, dirt 9.0 -> 2.8, pickup 12.8 -> 6.5, footsteps 1.8-3.2. Among all 54 knock-family effects of the map bank, each surface's own effect is now the closest match to its PCSX2 knock. What's left in the pickup: its streamed second part (`0x1F8`, `BVAG` waves) starts ~70 ms later in PCSX2 (stream start-up; not modelled). PCSX2 also has a constant ~3.2 kHz background at about -50 dB between events (the forest ambience), which the port doesn't play yet: no effect command in the session log starts it (every logged effect plays), so it probably comes from the stream side, like music.

**Thermal goggles (GPU renderer):** the effect makes ~11,000 sprites a frame, 4,500 of them reading their own output, interleaved with ordinary ones; with "reads the snapshot" a per-segment flag every switch closed a segment (~1,900 segments and 238 submits a frame, GPU worker the bottleneck: the emulation thread waited 1.7M times for queue space in 240 VBlanks). Now: the flag is per primitive (kind word bit 8, `g_snap` in the shader), so ordinary primitives and whole-primitive commands that don't read their output share snapshot segments (a block-level hazard inside a segment still splits it; page hazards with ordinary primitives get a barrier from the emulation thread, which closes it); and 32 segments per submit instead of 8 (`MGO_GPU_SEGS`). GPU and software renderers report the same differences as before (`MGO_GS_GPU=2`), instruction counts and frames unchanged. Thermal state: ~33 -> ~45 VBlanks/s; other states unchanged. What's left there is ~1,330 genuine read-after-write steps a frame (each sprite reads what the one before wrote), each a segment with a copy and barriers: the GPU time (~3.6 s for 240 VBlanks) is now the limit; running such chains inside one dispatch (one workgroup, in order) would be the next step.

**Thermal goggles, second pass (new savestates: forest, city, chaff).** The ~1,330 "genuine" read-after-write steps weren't: the passes draw bilinear 8x2-pixel sprites into a 32-bit buffer that read the same memory as 8-bit texels at v 4.5..5.5, but the texel estimate (`Gs::tex_read_rect`) took the vertices' range (to 6.5) minus a rounding margin, so each row of sprites seemed to read the column the previous row wrote and closed a GPU segment. Now `Gs::tex_read_runs`: for sprites, the coordinates actually sampled at the first and last covered pixel (as `draw_sprite` and the shader compute them; an exact integer needs no margin), and the wrapped texels as runs of columns / rows instead of one bounding box (region repeat picks scattered ones). Forest thermal 39 -> 43-44 VBlanks/s, city 44 -> 52, the earlier thermal state 44 -> 54 (segments 350k -> 246k and GPU time -27% per 240 VBlanks); chaff (48, emulation-thread bound: only ~100 waits for the GPU) and a normal match (80) unchanged. Final frames identical to the previous build, same instruction counts, and the GPU / software comparison (`MGO_GS_GPU=2`) reports exactly the same differences as before (they predate this).

**Chaff (emulation-thread bound).** Profile of the chaff state: VU0 macro mode (COP2 arithmetic from EE code) ~16% of the emulation thread, VU1 compiled code 23% (one transform loop alone 9.5%), GS front end (`gif_qword` / `vertex_kick` / `submit_draw`) ~20%, EE compiled code 8% spread thin, block entry checks ~6%. The VU0 arithmetic was one generic function switching on operand source and operation per lane; now one instance per source / operation / destination, four lanes in SSE (same IEEE results: separate multiply and add, MAXPS / MINPS are exactly the comparisons used). Chaff 49.7 -> 53.3 VBlanks/s (VU0 ~16% -> ~5%), a normal match 85 -> 87; instruction counts and frames identical. The VU1 loop's generated code is ~38 x86 instructions per pair for ~1.2 of arithmetic (overflow clamp, destination blend, flags; the dead-flag path already applies from the 4th pair): the next gain there needs a deeper rework of the VU recompiler.

**Streams: music, ambience, jingles (`snd.cpp` `Music` / `Stream`).** The driver routes ring commands by top byte: `0x40`-`0x56` effects, `0x80`-`0xA7` the music player (`mtast`), `0xC0`-`0xDC` two VAG stream channels (`vagst.c`). The EE reads the stream files from disc into its own memory (records `{tag, size incl. this header, 0, chunk count}`; tag `0x110001` music, `0x100001` VAG), tells the driver where the header is, and then **feeds it only as far as the driver's status allows**; the driver writes that status into the EE's status block every tick, and the EE answers most stream "commands" (`0x8A`-`0x9E`, `0xC8`-`0xD5`) from it without sending anything. The port wrote none of it, so the EE started a stream once (`0xCD` / `0x92` in the logs) and then waited forever: no music, no ambience, no jingles.
- `BGM_2.DAT`: 119 **MTAF** songs; `VOX_2.DAT`: 2,840 `VAG1` (mono) and 270 `VAG2` (stereo) streams with names in their headers (`ol_jgl_strt_01` / `winn` / `lose`: the round jingles; `ene_*`, `rnod*`, `m550_*` ...).
- **VAG channels**: `0xCD|ch` start (a = the 0x40-byte header: "VAG1"/"VAG2", BE size at 0x0C, BE rate at 0x11), `0xD2|ch` feed (a, b chunks of 0x800 per side; stereo = 0x800 left + 0x800 right), `0xC3` play, `0xC4` stop, `0xC5` pause, `0xD9` volume (bits 21-27 fade, 14-20 pan, 7-13 volume, 0-6 trim, through the effects' sdlib curve). Status at `S + 0x50 + ch * 0x18`: state (1 idle, 2 starting, 3 ready, 4 playing, 5 paused), pitch | chunk size << 19, stereo | bytes played << 1, bytes received, **chunks the EE may have fed** (15 ahead of the player: a ring of 16), chunks fed. The EE's stream object waits for state >= 3, sends `0xC3`, and feeds a buffer when "may have fed" >= fed + its count. The driver's SPU buffer starts silent, so a stream begins with 0x1000 bytes of silence (added to its length).
- **Music (MTAF)**: `0x92` start (a = the 0x800-byte header: `HEAD` block size at 0x60, loop points at 0x58 / 0x5C >> 8, per-track entries every 0xE0 from 0x100: codec type, volume, initial level, and **24 volume presets** {level, fade} at +0x28), `0x97` feed (a, b blocks; the same buffer twice is ignored), `0x83` play, `0x84` stop with a fade (bits 7-13 x 100 ms, >= 300 ms), `0x88` master volume + fade, `0x87` / `0xA3` track volume (+ fade), `0x89|n` apply preset n, `0xA6|n` queue preset n for the next play, `0xA1` gain mode, `0x91` 2 / 3 pause / resume. Status at `S + 0`: state byte, blocks the EE may have fed (fed + free ring blocks - 1; ring 0x7000 bytes), blocks fed, positions with the loop applied, frames played, song position, block size, loop points. The driver decodes on the IOP and mixes the tracks into **48 kHz stereo frames of 256 samples** for the SPU2's PCM input: one block per frame, 0x110 bytes per stereo track = a 16-byte header (per side a start step row and start sample) + 256 4-bit codes per side, decoded through a **32-row x 16 table of {delta, next row}** and mixed at master x track volume x category gain x fade >> 14 each. Every song here uses codec 0 (type 0x100 decodes the same unless a global mode bit is set). The two tables (decoder, 0x800 bytes at image 0x12560; gains per category / mode, 0x100 at 0x12460) are read from the disc's `sddrv_mn.irx` at run time, like the built-in waveforms.
- Checked offline with small harnesses that drive `snd.cpp` the way the EE's stream object does (start, wait for "ready", play, feed as allowed): `ol_jgl_strt_01` plays as a 6 s stereo jingle; BGM song 0 is **the forest ambience** (the song whose header was in EE memory in a Lost Forest match savestate). With preset 2 (the match sends `A6000002` before its start) its band levels match PCSX2's background between events within 0.9 dB on average (preset 1 gave +6-9 dB below 1.6 kHz: track 1 is the low layer). Fades in over 3 s as the preset says.
- **Savestates keep the stream state** (optional `SNS1` block after `SND1`: the music player and both channels with their rings, counters, fades and decoder state), because the EE's stream objects in the saved memory wait on the driver's counters: without it a state saved mid-stream resumed without music until the next map / menu (states saved before this still do). Checked by saving and loading the block in the middle of a song and of a jingle: the continuation is sample-identical to an uninterrupted run.
- **Voices as the driver allocates them** (from its note-on): every MIDI channel is monophonic (a channel is only polyphonic after CC127, which no sequence on the disc sends), so a note takes over its channel's voice and cuts the previous note; else a free voice; else the sounding (not releasing) voice of the effect with the lowest priority (header byte 1) below this one's; else the note doesn't play. 44 effect voices and 44 sequence slots (the SPU2's 48 voices less the four the streams use). Before, every note got its own voice and released over the next ones: the weapon-drop arpeggio (`0x002`) rang note into note where the game cuts each one.
- The running-effects table the driver writes at `S + 0x8C` (per sequence slot {ID | key << 13, serial}, `0x1FFF` free) is written too; the EE code doesn't seem to read it (no `0x47` / `0x48` queries anywhere), so it changes nothing so far.
- The **rocket's flight loop** (`0x08A`: a doppler portamento into two notes held in an endless loop, stopped by serial when the rocket despawns) played at about -35 dB for the whole flight, while in PCSX2 only the launch whoosh (`0x089`) is heard. After the voice-allocation change above the user reports it sounds right; why that fixed it isn't confirmed yet.
- Open: (2) the weapon drop's **first note** (key 71) doesn't sound in PCSX2; the rest of the arpeggio matches.
- **Reverb** (checked against two PCSX2 recordings: the menu click, whose tail PCSX2 lets decay over ~2 s where the port cut it off, and the death sound). EE command `0x06` is the driver's `0x51`: reverb mode in bits 0-3 (this game only ever sends `06000A0A`: mode 10) and a depth in bits 7-13 (20), set on both SPU2 cores through sdlib (export 14), which on a mode change disables the effect, clears the work area, sets libsd's effect attributes and ramps EVOL from 0 to depth << 8 (7/8 of the way left per step); the same mode only ramps EVOL. Mode 10 is passed to sdlib as libsd's mode 4 (studio C / "studio large"); libsd rejects modes >= 10 and keeps the registers it had. **CC91** on a channel turns its reverb send on and, when higher than before, sets the depth (sdlib with the driver's raw mode, so in mode 10 sdlib's mode becomes 10: the buffer is cleared once and studio C stays). At note-on a voice sends to the reverb when its effect's header byte 3 bit 0 is set (unless the mode is 10), or else when its channel has a CC91 value: in a match (mode 10) only the 171 CC91 effects of 2,067 use it (the death sound, menu sounds, pickups...). The unit is the documented PS1 / SPU2 algorithm (same / cross reflections through an IIR, four combs, two all-pass filters) on 32 registers, run at half rate (delays in 8-byte units = 4 samples) with half-band filters to and from it; libsd's ten presets (from image `0x4DE0`, 4 bytes + 32 registers each) and work-area sizes (`0x4DB8`, 8-byte units) are read from the disc at run time. Menu click: tail 13.5 dB below the peak after 0.2 s (PCSX2 12.8), decay 37 dB/s (33.6), same spectrum (2-8 kHz, nothing above 12 kHz) and decorrelated stereo. Death sound: the reverb fills the gaps between its four built-in repeats as in PCSX2 (-32 / -26 dB there vs -33 / -38; before: -51). The new recordings are ~4-5 dB quieter than the port overall: PCSX2's output volume was set to 65% (-3.7 dB) just before they were made.
- **Ducking**: EE command `0x04` 0x0C-0x12 picks the driver's ducking mode (0x0C -> 4, 0x0D / 0x0E -> 0, 0x0F-0x12 -> 1-4; 0x0C and 0x0D also start a 501 ms crossfade); every effect is scaled by an 8 x 8 table [mode][category] / 128 after the volume curve, the category being header bits 17-19 (only 0 and 1 occur: 2,010 and 57 effects). Mode 4 (`0400000C`, sent for the round intro and the in-match menu) puts category 0 at 64/127 (-6 dB); `0400000D` brings it back. The table is read from the driver (image `0x137E8`).
- `0x54` is a global effects fade (level bits 0-6, time bits 7-13 x 100 ms) for effects without header flag bit 3 (not seen in the logs; done). `0x07` 0 / 2 is forwarded to the music player as `0xA1` (gain mode; the highest set bit wins). `0x08` (every other frame) is the camera's yaw (6 bits), which the driver adds to the pan of effects with header bit 16: none on this disc, so it is ignored (before, it went to the update path and could touch effect ID 0). `0x09` with 0 = stop every effect. Savestates keep the reverb and ducking modes (stream block layout 2) and the pan mode (layout 3; older states keep whatever mode is current); older ones get the game's own `06000A0A`.
- Header word 3 (bytes 12-15) is flags: bit 0 plays during pause (`0x4A` 2/3; not modelled), bit 1 ignores updates, bit 3 2D (no distance, start or update; also exempt from the `0x54` fade), bit 4 no direction, bits 12-15 a random extra distance at start (`rnd % n * (127 - distance) * 14 / 127`, added to the distance; 502 effects), bits 17-19 the ducking category. All modelled now except pause. **Per-key detuning**: an effect whose class (header byte 0) isn't 0 starts with a pitch offset from a 16-entry table (1/128 semitone: 0, -64, +64, -32, +32, -48, +48, +80 ... +192, +16) picked by the play key's low 4 bits (`0x0C1`, `0x2C7`, `0x0C3` ... are common); 1,772 effects have a class. Read from the driver (image `0x28240`). Footsteps vs PCSX2 after these: 3.2 -> 2.1 and 1.8 -> 1.2 dB.
- Not done: MTAF codecs other than 0; surround mode; `0xA4`; per-track status words (`S + 0x2C`).

**Still open:** voices (VAG streams are in; whether the game plays its voice lines through them is unchecked); the other Konami functions and SysEx (`7D 20 01`, `7D 21 05` in 3,591 sequences each); reverb; the 0x43 `a` word (distance / pan?) and extra bits; `0x08` / `0xD9` (volumes?); stopping effects (the serial in `c`); the Konami controllers (30/62 loops for ambient sounds, portamento, 102-109) and SysEx; reverb; which of two banks with overlapping IDs (100-595 vs 175-639) the driver prefers; exact volume scaling. `sddrv_mn.irx` (decrypted above) has the answers: its internal command switch is the 167-entry jump table at `.rodata` `0x12D68` (indexed by the top byte of 16-byte queue entries, cases `0x83`-`0xA6`), and a 128-entry table at `0x13348` looks like the MIDI controller switch.

5. **Graphics:** VIF1/GIF/GS/VU1 core done (no depth test, lines, fog; 1x software output). Then **network adapter presence, pad, sound (SPU2), network** (libeenet → OS sockets; see the Network sections).
6. **Static recompiler:** translate `MGS3_N.ELF` + the stage overlays to C against this runtime, verified against the interpreter.
4b. **Find the overlay loader** (who writes `0x0031A000`+, and from which archive) and its decryption or decompression. Without it, the port can't get this code from the disc.
5. Decode the P2P packet format (`NetPeer_BuildPacket_maybe` / `ParsePacket`) and the KMsg command table (the request wrappers plus the receive dispatcher).
6. Contact the Save MGO / revival community: compare the KMsg header and command IDs with their server before going further.
7. Decompile `GV_FrameTick_maybe` and the actor list, to name the frame loop's pieces (input, actors, rendering, sound).
8. Find where `g_FileTable` device bytes are set (the HDD/host selection) and confirm the host-redirect plan.
9. Apply Sony SDK function signatures (FunctionID / BSim) to bulk-name the `0x00180000`+ range.
