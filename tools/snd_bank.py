"""Inspect a stage sound bank (section 7F000010 of a STAGE*.DAT stage; read-only).

Layout so far (see docs/NOTES.md "Sound"): chunks of {char tag[4]; u32 size; ...}
    IPSQ  file header: u32 0x38, u32 offset of the sample data chunk, u32 sample bytes, u32 1
    IWAV  wave table   (16-byte entries)
    IA3P  (0x400 bytes, zeros so far), then TPAT: the instruments this bank provides,
          {patch, bank select * 2, 1, program * 2}; sequences pick them by CC32 + program
          from any loaded bank
    IPAT  patches      (16-byte entries)
    ISEQ  sequences: per sound, a 16-byte header then a standard MIDI file (MThd + MTrk)
    BVAG / TERM / BPVG  PS-ADPCM sample data (BPVG: u32 size, then the samples)

Usage:
    python tools/snd_bank.py <7F000010.bin> [--waves] [--seqs N] [--wav-out DIR]
--wav-out decodes every wave to DIR/wave_NNN.wav (keep under disc/: game data, git-ignored).
"""
import os
import struct
import sys
import wave

ADPCM_K = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]


def adpcm_decode(data, start, max_bytes=None):
    """PS-ADPCM from `start` until a block with the end flag (bit 0 of byte 1). Returns (samples, blocks)."""
    out = []
    h1 = h2 = 0
    pos = start
    blocks = 0
    end = len(data) if max_bytes is None else min(len(data), start + max_bytes)
    while pos + 16 <= end:
        hdr, flags = data[pos], data[pos + 1]
        shift, filt = hdr & 0x0F, min(hdr >> 4, 4)
        k0, k1 = ADPCM_K[filt]
        for i in range(14):
            b = data[pos + 2 + i]
            for nib in (b & 0x0F, b >> 4):
                s = (nib << 12) & 0xFFFF
                if s & 0x8000:
                    s -= 0x10000
                s >>= shift
                s += (h1 * k0 + h2 * k1 + 32) >> 6
                s = max(-32768, min(32767, s))
                out.append(s)
                h2, h1 = h1, s
        blocks += 1
        pos += 16
        if flags & 1:
            break
    return out, blocks


def chunks(d):
    out = {}
    o = 0x40 if d[:4] == b"IPSQ" else 0
    tags = [b"IWAV", b"IA3P", b"IPAT", b"ISEQ", b"BVAG", b"TERM", b"BPVG"]
    for t in tags:
        i = d.find(t, o)
        if i >= 0:
            out[t.decode()] = i
    return out


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    d = open(argv[1], "rb").read()
    hdr = struct.unpack_from("<4I", d, 4)
    print(f"IPSQ: {[hex(x) for x in hdr]}  file {len(d):,} bytes")
    c = chunks(d)
    order = sorted(c.items(), key=lambda kv: kv[1])
    for i, (t, o) in enumerate(order):
        nxt = order[i + 1][1] if i + 1 < len(order) else len(d)
        print(f"  {t} at 0x{o:X}, {nxt - o - 4:,} bytes to the next chunk; words {[hex(x) for x in struct.unpack_from('<3I', d, o + 4)]}")
    data0 = c["BPVG"] + 8
    # Waves: 16-byte entries from IWAV + 8 up to IA3P.
    waves = []
    o = c["IWAV"] + 8
    while o + 16 <= c["IA3P"]:
        adsr1, adsr2, off, rate, ln, b0, vol, pan, b3 = struct.unpack_from("<HHIHHBBBB", d, o)
        waves.append(dict(adsr1=adsr1, adsr2=adsr2, off=off, rate=rate, len=ln, b0=b0, vol=vol, pan=pan, b3=b3))
        o += 16
    print(f"waves: {len(waves)}")
    if "--waves" in argv:
        for i, w in enumerate(waves):
            s, blocks = adpcm_decode(d, data0 + w["off"])
            print(f"  {i:3d}: off 0x{w['off']:06X} rate {w['rate']} len {w['len']} vol {w['vol']} pan {w['pan']} "
                  f"adsr {w['adsr1']:04X}/{w['adsr2']:04X} b0 {w['b0']:02X} b3 {w['b3']:02X} -> {blocks} blocks, peak {max(map(abs, s)) if s else 0}")
    if "--wav-out" in argv:
        out = argv[argv.index("--wav-out") + 1]
        os.makedirs(out, exist_ok=True)
        for i, w in enumerate(waves):
            s, _ = adpcm_decode(d, data0 + w["off"])
            with wave.open(os.path.join(out, f"wave_{i:03d}.wav"), "wb") as f:
                f.setnchannels(1); f.setsampwidth(2); f.setframerate(w["rate"] or 44100)
                f.writeframes(struct.pack(f"<{len(s)}h", *s))
        print(f"wrote {len(waves)} waves to {out}")
    # Patches.
    pats = []
    o = c["IPAT"] + 8
    while o + 16 <= c["ISEQ"]:
        pats.append(struct.unpack_from("<16B", d, o))
        o += 16
    print(f"patches: {len(pats)} (first: {[' '.join(f'{b:02X}' for b in p) for p in pats[:3]]})")
    a3 = [struct.unpack_from("<4B", d, o) for o in range(c["IA3P"] + 8, c["IPAT"], 4)]
    print(f"IA3P entries: {len(a3)} (first: {a3[:6]})")
    # Sequences: a 16-byte header then MThd ... until the next header.
    seqs = []
    o = c["ISEQ"] + 8
    end = c["BVAG"]
    while o < end:
        m = d.find(b"MThd", o, end)
        if m < 0:
            break
        h = d[m - 16:m]
        trk = d.find(b"MTrk", m)
        tl = struct.unpack_from(">I", d, trk + 4)[0]
        seqs.append((m - 16, h, d[trk + 8: trk + 8 + tl]))
        o = trk + 8 + tl
    print(f"sequences: {len(seqs)}")
    n = int(argv[argv.index("--seqs") + 1]) if "--seqs" in argv else 0
    for i, (at, h, trk) in enumerate(seqs[:n]):
        print(f"  {i:3d} at 0x{at:X}: hdr {h.hex(' ')}  track {len(trk)} bytes: {trk[:40].hex(' ')}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
