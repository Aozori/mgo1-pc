"""Write a PCSX2 cheat file that points MGS3 Subsistence disc 2 (SLUS-21243) at a
local test server, so PCSX2 can join the same server as mgo1-run.

    python -I tools/make_pnach.py                  # the PC's LAN address, web port 80
    python -I tools/make_pnach.py --ip <address> [--web-port 8080] [-o file]

The file holds three patch groups, each applied only while the online config is
loaded (the same check the revival cheat uses: the u16 at 0x01322414 is "tt",
from "http" in the config's web base):

  skip-dnas    Dnas_Check (0x0036B1E8) returns 0 at once; the DNAS servers are gone.
               (mgo1-run does the same unless --keep-dnas.)
  no-blowfish  KMsg_BlowfishPayload (0x00199F38) returns at once: plain payloads,
               as mgops expects. (mgo1-run: unless --kmsg-crypto.)
  local-server writes the address into the working config at 0x01322260:
               web base (+0x1B3) = http://<address>[:port]/us/mgs3/,
               gateway host (+0x1F3) and STUN host (+0x233) = <address>.
               Both hosts are used as dotted IPv4 directly (KMsg_ConnectBlocking
               parses it; libeenet's gethostbyname2 returns numeric names without a
               lookup), so no DNS setup is needed.

The address must be one PCSX2's guest can reach on this PC: its LAN address, not
127.0.0.1 (that is the PS2's own loopback). The servers must listen on that address
too: start them with tools\\play_local.cmd -Address lan. The default output goes to
disc/pcsx2/ (git-ignored, since it holds your address); copy it into PCSX2's cheats
folder as SLUS-21243_D46FD7EB.pnach (keep a copy of the file that is there) and
enable cheats for the game.
"""
import argparse
import ipaddress
import socket
import sys
from pathlib import Path

CONFIG = 0x01322260                  # *(0x002DA768): the working online config
SENTINEL = (0x01322414, 0x7474)      # "tt" of "http" in the web base (config + 0x1B4)
WEB, GATE, STUN = 0x1B3, 0x1F3, 0x233
FIELD = 0x40                         # each string field: 64 bytes (gateway port at +0x274)
CRC = "D46FD7EB"                     # disc 2 executable


def lan_address() -> str:
    # The address Windows would send from to reach the internet; connecting a UDP
    # socket sends nothing (192.0.2.1 is TEST-NET, only used to pick a route).
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))
        return s.getsockname()[0]
    finally:
        s.close()


def cond() -> str:
    a, v = SENTINEL
    return f"patch=1,EE,D{a & 0x0FFFFFFF:07X},extended,0000{v:04X}"


def write_lines(addr: int, data: bytes) -> list[str]:
    """Conditional writes of data at addr: bytes up to a word boundary, then words."""
    out, i = [], 0
    while i < len(data):
        a = addr + i
        if a % 4 == 0 and i + 4 <= len(data):
            word = int.from_bytes(data[i:i + 4], "little")
            out += [cond(), f"patch=1,EE,2{a & 0x0FFFFFFF:07X},extended,{word:08X}"]
            i += 4
        else:
            out += [cond(), f"patch=1,EE,0{a & 0x0FFFFFFF:07X},extended,000000{data[i]:02X}"]
            i += 1
    return out


def field(offset: int, text: str) -> list[str]:
    raw = text.encode("ascii") + b"\0"
    if len(raw) > FIELD:
        sys.exit(f"'{text}' is too long for its {FIELD}-byte field")
    raw += b"\0" * (-(CONFIG + offset + len(raw)) % 4)   # pad to a word boundary
    return write_lines(CONFIG + offset, raw[:FIELD])


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--ip", help="server address as PCSX2 reaches it (default: this PC's LAN address)")
    ap.add_argument("--web-port", type=int, default=80)
    ap.add_argument("-o", "--output", type=Path, default=Path("disc/pcsx2") / f"SLUS-21243_{CRC}.pnach")
    args = ap.parse_args()

    ip = args.ip or lan_address()
    addr = ipaddress.IPv4Address(ip)             # dotted IPv4 only: the game parses it as such
    if addr.is_loopback:
        sys.exit("127.x is the PS2's own loopback inside PCSX2; use this PC's LAN address")
    host = str(addr)
    web = f"http://{host}{'' if args.web_port == 80 else f':{args.web_port}'}/us/mgs3/"

    lines = ["gametitle=Metal Gear Solid 3: Subsistence (Disc 2) [SLUS-21243] (local test server)", ""]
    lines += ["comment=skip-dnas (Dnas_Check returns 0)"]
    lines += write_lines(0x0036B1E8, bytes.fromhex("00000224" "0800E003" "00000000"))   # li v0,0; jr ra; nop
    lines += ["", "comment=no-blowfish (KMsg_BlowfishPayload returns)"]
    lines += write_lines(0x00199F38, bytes.fromhex("0800E003" "00000000"))             # jr ra; nop
    lines += ["", f"comment=local-server (web base, gateway and STUN host)"]
    lines += field(WEB, web) + field(GATE, host) + field(STUN, host)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text("\n".join(lines) + "\n", encoding="ascii")
    print(f"wrote {args.output} (server {host}, web base {web})")


if __name__ == "__main__":
    main()
