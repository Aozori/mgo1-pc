"""Decode a log of in-match packets (MGO_P2P_LOG=file mgo1-run ...). See docs/P2P_PROTOCOL.md.

Usage: python tools/p2p_decode.py <log> [--quiet] [--limit N]
  prints every message, then a summary per channel and code with how many matched their layout.
  --quiet: the summary only

Also holds the packet compression as functions (compress / decompress), for tools.
"""
import argparse
import collections
import struct

# ---- packet compression: LZSS, 512-byte window starting at position 1, up to 17 bytes per match ----
WINDOW, LOOKAHEAD, BREAK_EVEN = 512, 17, 1


def decompress(data):
    """Bits, most significant first: 1 + 8-bit literal, or 0 + 9-bit window position (0 = end) + 4-bit length - 2."""
    bits = int.from_bytes(data, "big")
    left = len(data) * 8

    def take(n):
        nonlocal left
        left -= n
        if left < 0:
            raise ValueError("ran out of data")
        return bits >> left & ((1 << n) - 1)

    win, pos, out = bytearray(WINDOW), 1, bytearray()
    while True:
        if take(1):
            run = [take(8)]
        else:
            at = take(9)
            if at == 0:
                return bytes(out)
            run = None
            n = take(4) + BREAK_EVEN + 1
        for i in range(1 if run else n):
            c = run[0] if run else win[(at + i) % WINDOW]
            out.append(c)
            win[pos] = c
            pos = (pos + 1) % WINDOW


def compress(data):
    """A valid encoding (longest match, first found); the game's own may pick other, equally long matches."""
    acc, n, win, pos, i = 0, 0, bytearray(WINDOW), 1, 0

    def put(v, k):
        nonlocal acc, n
        acc, n = acc << k | v, n + k

    while i < len(data):
        best, at = 0, 0
        for p in range(1, WINDOW):
            # (only bytes already written count, and the run must not overtake the write position)
            k = 0
            while k < LOOKAHEAD and i + k < len(data) and (p + k) % WINDOW != pos and win[(p + k) % WINDOW] == data[i + k]:
                k += 1
            if k > best and (i >= WINDOW - 1 or p + k <= pos):
                best, at = k, p
        if best > BREAK_EVEN:
            put(0, 1), put(at, 9), put(best - BREAK_EVEN - 1, 4)
        else:
            best = 1
            put(1, 1), put(data[i], 8)
        for c in data[i:i + best]:
            win[pos] = c
            pos = (pos + 1) % WINDOW
        i += best
    put(0, 10)
    pad = -n % 8
    return (acc << pad).to_bytes((n + pad) // 8, "big")


# ---- messages ----
CHANNELS = {0x01: "control", 0x02: "properties", 0x60: "OnlineItemMan", 0x62: "game rules", 0x63: "OnlineItemChara2",
            0x64: "HeadUpDisplay", 0x66: "OnlineClaymoreMan", 0x67: "RadioVoiceMan", 0x68: "VoiceChat",
            0x69: "VoiceChat data 0", 0x6A: "VoiceChat data 1", 0x6B: "VoiceChat data 2", 0x6C: "OnlineBookMan",
            0x6D: "OnlineMushRoomMan", 0x6E: "OnlineStageCBoxMan", 0x6F: "OnlineInspectCamera"}

# Player messages: code -> (name, struct formats the rest of the payload may have)
PLAYER = {
    0x00: ("position", ["3f"]),
    0x01: ("rotation", ["3h"]),
    0x02: ("voice", ["3B3hH"]),
    0x03: ("stamina, battery", ["2B2HB", "2B2HBB"]),
    0x04: ("damage", ["B2h3B"]),
    0x05: ("life (from the host)", ["H"]),
    0x06: ("movement", ["B"]),
    0x07: ("death", ["2B"]),
    0x08: ("weapon action", ["2B", "2B3hI"]),
    0x09: ("hit reaction", ["2BH"]),
    0x0A: ("action 0A", ["2B", "4B"]),
    0x0B: ("action 0B", ["B", "B3hH"]),
    0x0C: ("action 0C", ["BH"]),
    0x0D: ("action 0D", ["3B", "3B4h"]),
    0x0E: ("action 0E", ["B", "B6h"]),
    0x0F: ("action 0F", ["Bh"]),
    0x10: ("action 10", ["I", "I2B3h"]),
    0x11: ("action 11", ["B3hBH"]),
    0x12: ("first-person view", ["B", "B3hI"]),
    0x13: ("item, weapon in hand", ["3B"]),
    0x14: ("hit effect", ["BHB6h"]),
    0x15: ("camouflage index", ["BH"]),
    0x16: ("flag 16", [""]),
    0x17: ("aim", ["3h"]),
}


def messages(pkt):
    """(header, sequence or None, payload) for each message after the packet's own u16 sequence."""
    i = 2
    while i < len(pkt):
        hdr, n = struct.unpack_from("<HB", pkt, i)
        i += 3
        if hdr & 0x2000:
            n |= pkt[i] << 8
            i += 1
        seq = None
        if hdr & 0x1000:
            seq = pkt[i]
            i += 1
        if i + n > len(pkt):
            raise ValueError("message runs past the packet")
        yield hdr, seq, pkt[i:i + n]
        i += n


def describe(ch, data):
    """(label, whether the payload has a known layout, fields)"""
    if 0x40 <= ch < 0x60:
        p, s = divmod(ch - 0x40, 3)
        name, fmts = PLAYER.get(data[0], ("?", []))
        for f in fmts:
            if struct.calcsize("<" + f) == len(data) - 1:
                return "player %d.%d %02X %s" % (p, s, data[0], name), True, struct.unpack("<" + f, data[1:])
        return "player %d.%d %02X %s" % (p, s, data[0], name), False, data[1:].hex()
    label = CHANNELS.get(ch, "object %03X" % ch if ch >= 0x400 else "channel %02X" % ch)
    return "%s%s" % (label, " %02X" % data[0] if data and ch in (1, 2, 0x62, 0x64) else ""), None, data.hex()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--limit", type=int, default=0)
    a = ap.parse_args()
    total, bad, packets = collections.Counter(), collections.Counter(), 0
    for line in open(a.log):
        v, way, peer, *h = line.split()
        pkt, packets = bytes.fromhex(h[0]), packets + 1
        if not a.quiet:
            print("%s %s peer %s seq %d (%d bytes)" % (v, way, peer, struct.unpack_from("<H", pkt)[0] & 0x7FFF, len(pkt)))
        for hdr, seq, data in messages(pkt):
            ch = hdr & 0x7FF
            if hdr & 0x4000:                # acknowledgement (+ the time it was held, when it answers a ping)
                label, ok, f = "ack of %03X" % ch, True, data.hex()
            else:
                label, ok, f = describe(ch, data)
            total[way, label] += 1
            bad[way, label] += ok is False
            if not a.quiet:
                print("    %s%s %s" % (label, " #%d" % seq if seq is not None else "", f))
        if a.limit and packets >= a.limit:
            break
    print("%d packets" % packets)
    for (w, k), n in sorted(total.items()):
        print("  %s %-34s %5d%s" % (w, k, n, "  (%d with an unknown layout)" % bad[w, k] if bad[w, k] else ""))


if __name__ == "__main__":
    main()
