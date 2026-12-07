// Native sound driver (see snd.h and docs/NOTES.md "Sound").
//
// Banks: a stage's raw section 7F000010 holds one or more IPSQ banks back to back
// (each followed by 8 bytes). Per bank: IWAV waves {ADSR1, ADSR2, sample offset,
// rate, length, vol}, IPAT patches {wave, vol, pan, root key}, TSEQ (effect ID ->
// flags << 24 | sequence offset in ISEQ), ISEQ (16-byte header + a standard MIDI
// file per sequence), and the PS-ADPCM samples after "TERM", "BPVG", size.
//
// Modelled after Konami's driver (sddrv_mn.irx, decrypted from MODNCD.IPK; read, not
// copied): 12-bit effect IDs resolve to the most recently loaded bank that has them;
// instruments by (bank select, program) through the driver's never-cleared registry of
// every loaded TPAT; the Konami controller functions for envelope overrides
// (0x500-0x507), loops (0x3200 / 0x3280), sample start (0x680 / 0x681) and key changes
// (0x400); portamento (CC5/65/84) and vibrato (CC1/21/26) on the driver's 100 Hz tick;
// RPN through CC38; commands 0x44 (stop) and 0x46 (pitch), and the others as parameter
// updates of running effects, matched by serial or by ID + key; distance attenuation
// from `a` bits 7-13.
// Streams: the music player (MTAF) and two VAG stream channels, fed by the EE (see Music / Stream).
// Not modelled: the stream latency of waves kept in IOP memory (BVAG). The driver ignores
// SysEx and Konami functions missing from its table (0x508, 0x686); the table's others
// (0x0-0x3, 0x180, 0x300, 0x380-0x382, 0x800 / 0x801, 0x1000) aren't used by this disc.
#include "snd.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "iso.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

namespace {

uint16_t u16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
uint32_t u32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

// ---------------------------------------------------------------------------
// Banks

struct Wave { uint16_t adsr1 = 0, adsr2 = 0; uint32_t off = 0; uint16_t rate = 44100, len = 0; uint8_t vol = 127; };
struct Patch { uint16_t wave = 0; uint8_t vol = 127, pan = 64, root = 60; };

struct Bank {
    uint32_t lba = 0, slot = 0;
    uint32_t type = 0;               // IPSQ header word 3 (0 shared, 0xFFFF characters, 0xFFFE mode, 1 stage)
    std::vector<uint8_t> d;          // the bank's bytes, from its IPSQ header to the end of the samples
    std::vector<Wave> waves;
    std::vector<Patch> patches;
    std::vector<uint32_t> tseq;
    uint32_t iseq = 0, samples = 0;  // offsets in d: first sequence, first sample byte
    uint32_t bvag = 0;               // offset in d of the BVAG chunk's data: waves whose offset has bit 31
                                     // set live there (the driver keeps them in IOP memory and streams them)
    uint32_t wave_data(const Wave& w) const { return (w.off & 0x80000000u) ? bvag + (w.off & 0x7FFFFFFFu) : samples + w.off; }
    // TPAT: the instruments this bank provides, {patch, bank select * 2, count, program * 2}.
    // Sequences pick instruments by bank select (CC32) and program, from any loaded bank.
    struct Inst { uint16_t patch; uint8_t bank, count, prog; };   // (TPAT: first patch is 9 bits, bit 8 in the bank byte)
    std::vector<Inst> insts;

    const uint8_t* sequence(uint32_t id) const {   // its 16-byte header, or nullptr
        if (id >= tseq.size() || tseq[id] == 0x00FFFFFFu) return nullptr;
        uint32_t o = iseq + (tseq[id] & 0xFFFFFF);
        if (o + 16 + 14 > samples || std::memcmp(&d[o + 16], "MThd", 4) != 0) return nullptr;
        return &d[o];
    }
};

// Chunk `tag` at a 4-byte aligned offset in [from, to) of b (-1 if none).
long find_tag(const std::vector<uint8_t>& b, size_t from, size_t to, const char* tag) {
    to = std::min(to, b.size());
    for (size_t o = (from + 3) & ~size_t(3); o + 8 <= to; o += 4)
        if (std::memcmp(&b[o], tag, 4) == 0) return (long)o;
    return -1;
}

std::shared_ptr<Bank> parse_bank(const std::vector<uint8_t>& raw, size_t start, size_t& next) {
    if (start + 0x40 > raw.size() || std::memcmp(&raw[start], "IPSQ", 4) != 0) return nullptr;
    uint32_t sample_chunk = u32(&raw[start + 8]), sample_size = u32(&raw[start + 12]);
    size_t end = start + (size_t)sample_chunk + sample_size;
    if (end > raw.size() || sample_chunk < 0x40) return nullptr;
    next = end + 8;
    auto b = std::make_shared<Bank>();
    b->d.assign(raw.begin() + (long)start, raw.begin() + (long)end);
    b->type = u32(&raw[start + 16]);
    const auto& d = b->d;
    long iwav = find_tag(d, 0x40, sample_chunk, "IWAV"), ia3p = find_tag(d, 0x40, sample_chunk, "IA3P");
    long ipat = find_tag(d, 0x40, sample_chunk, "IPAT"), tseq = find_tag(d, 0x40, sample_chunk, "TSEQ");
    long iseq = find_tag(d, 0x40, sample_chunk, "ISEQ");
    if (iwav < 0 || ipat < 0 || tseq < 0 || iseq < 0) return nullptr;
    if (std::memcmp(&d[sample_chunk + 8], "BPVG", 4) != 0) return nullptr;
    b->samples = sample_chunk + 16;
    for (long o = iwav + 8; o + 16 <= (ia3p > iwav ? ia3p : ipat); o += 16) {
        Wave w;
        w.adsr1 = u16(&d[o]); w.adsr2 = u16(&d[o + 2]); w.off = u32(&d[o + 4]);
        w.rate = u16(&d[o + 8]); w.len = u16(&d[o + 10]); w.vol = d[o + 13];
        if (!w.rate) w.rate = 44100;
        b->waves.push_back(w);
    }
    for (long o = ipat + 8; o + 16 <= tseq; o += 16) {
        if (std::memcmp(&d[o], "TSEQ", 4) == 0) break;
        Patch p;
        p.wave = u16(&d[o]); p.vol = d[o + 2]; p.pan = d[o + 3]; p.root = d[o + 4];
        b->patches.push_back(p);
    }
    uint32_t n = u32(&d[tseq + 4]) / 4;
    for (uint32_t i = 0; i < n && tseq + 8 + (long)i * 4 + 4 <= iseq; i++) b->tseq.push_back(u32(&d[tseq + 8 + i * 4]));
    b->iseq = (uint32_t)iseq + 8;
    long bvag = find_tag(d, 0x40, sample_chunk, "BVAG");
    b->bvag = bvag >= 0 ? (uint32_t)bvag + 8 : b->samples;
    long tpat = find_tag(d, 0x40, sample_chunk, "TPAT");
    if (tpat >= 0) {
        uint32_t tn = u32(&d[tpat + 4]) / 4;
        for (uint32_t i = 0; i < tn && tpat + 8 + (long)i * 4 + 4 <= ipat; i++) {
            const uint8_t* e = &d[tpat + 8 + i * 4];
            b->insts.push_back(Bank::Inst{(uint16_t)(e[0] | (e[1] & 1) << 8), e[1], e[2], e[3]});
        }
    }
    return b;
}

// ---------------------------------------------------------------------------
// Synthesis

constexpr int MAX_VOICES = 44;   // (the driver's effect voices: the SPU2's 48 less its four stream voices)
constexpr int MAX_SEQS = 44;     // (and its sequence slots)
const int ADPCM_K[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

// SPU ADSR (as the PS1/PS2 SPU computes it, one step per output sample).
struct Env {
    int level = 0, phase = 4, counter = 0;   // phase 0 attack, 1 decay, 2 sustain, 3 release, 4 off
    uint16_t a1 = 0, a2 = 0;
    void start(uint16_t adsr1, uint16_t adsr2) { a1 = adsr1; a2 = adsr2; level = 0; phase = 0; counter = 0; }
    void release() { if (phase < 3) { phase = 3; counter = 0; } }
    // One envelope step of shift / step (step: +7..+4 rising, -8..-5 falling).
    void tick(bool exp, bool rising, int shift, int step) {
        int cycles = 1 << std::max(0, shift - 11);
        int s = step << std::max(0, 11 - shift);
        if (exp && rising && level > 0x6000) cycles <<= 2;
        if (exp && !rising) s = s * level >> 15;
        if (++counter < cycles) return;
        counter = 0;
        level = std::clamp(level + s, 0, 0x7FFF);
    }
    void step() {
        switch (phase) {
            case 0:   // attack
                tick((a1 >> 15) & 1, true, (a1 >> 10) & 31, 7 - ((a1 >> 8) & 3));
                if (level >= 0x7FFF) { phase = 1; counter = 0; }
                break;
            case 1: {   // decay (exponential) to the sustain level
                int sustain = ((a1 & 15) + 1) * 0x800;
                tick(true, false, (a1 >> 4) & 15, -8);   // (decay rate = shift, step -8)
                if (level <= sustain) { level = std::min(level, sustain); phase = 2; counter = 0; }
                break;
            }
            case 2: {   // sustain until key off
                bool falling = (a2 >> 14) & 1;
                int st = (a2 >> 6) & 3;
                tick((a2 >> 15) & 1, !falling, (a2 >> 8) & 31, falling ? -8 + st : 7 - st);
                break;
            }
            case 3:     // release
                tick((a2 >> 5) & 1, false, a2 & 31, -8);
                if (level <= 0) phase = 4;
                break;
            default: break;
        }
    }
};

struct Seq;

struct Voice {
    bool on = false;
    int seq = -1, chan = 0, key = 0;
    int track = -1;                        // the track that started it (its trim)
    uint64_t age = 0;
    std::shared_ptr<Bank> bank;
    uint32_t blk = 0, loop = 0, end = 0;   // byte offsets in bank->d: next block, loop start, sample data end
    int16_t buf[28] = {};
    int bufpos = 28, h1 = 0, h2 = 0;
    bool last_block = false, finished = false;
    float prev = 0, cur = 0;
    uint32_t frac = 0;
    double rate_ratio = 1;                 // wave rate / output rate
    int root = 60;                         // the patch's root key
    int note = 60;                         // the key it plays (0x400 changes it)
    // Driver-tick (100 Hz) pitch modulation, in 1/128 semitone: a portamento offset that
    // steps toward 0 (porta_count ticks left), and the vibrato's phase / delay.
    int porta_off = 0, porta_step = 0, porta_count = 0;
    uint8_t vib_phase = 0, vib_delay = 0;
    uint32_t step = 0;                     // 16.16 samples per output sample
    int vel = 0;                           // (volume: see the voice levels in render)
    bool noise = false;                    // the SPU noise generator instead of a wave
    bool rev = false;                      // sends to the reverb (decided at note-on, as the driver)
    int noise_clock = 0, noise_timer = 0;
    uint16_t noise_level = 0;
    Env env;

    void decode_block() {
        const uint8_t* p = &bank->d[blk];
        int shift = p[0] & 15, filt = std::min(p[0] >> 4, 4), flags = p[1];
        int k0 = ADPCM_K[filt][0], k1 = ADPCM_K[filt][1];
        for (int i = 0; i < 14; i++) {
            for (int n = 0; n < 2; n++) {
                int nib = n ? p[2 + i] >> 4 : p[2 + i] & 15;
                int s = (int16_t)(nib << 12) >> shift;
                s += (h1 * k0 + h2 * k1 + 32) >> 6;
                s = std::clamp(s, -32768, 32767);
                buf[i * 2 + n] = (int16_t)s;
                h2 = h1; h1 = s;
            }
        }
        if (flags & 4) loop = blk;
        bufpos = 0;
        if (flags & 1) {   // end: repeat from the loop start, or stop after this block
            if (flags & 2) blk = loop;
            else last_block = true;
        } else {
            blk += 16;
            if (blk + 16 > end) last_block = true;
        }
    }
    float next_sample() {
        if (bufpos >= 28) {
            if (last_block) { finished = true; return 0; }
            decode_block();
        }
        return buf[bufpos++] * (1.0f / 32768.0f);
    }
};

struct Chan {
    uint8_t prog = 0, bank = 0, vol = 127, expr = 127, pan = 64, rpn_l = 127, rpn_m = 127;   // (the driver starts CC7 / CC11 at 127, CC10 at 64)
    uint8_t sel_hi = 0, sel_lo = 0;           // CC30 / CC62: Konami function selector
    // Portamento: CC65 on, CC5 time (driver ticks), the key it slides from (CC84; every
    // note and glide sets it; -1 after a reset, as the driver's 0xFF).
    int8_t porta_time = 0, last_key = -1;
    bool porta = false;
    int8_t vib_depth = 0;                     // vibrato: CC1 depth, CC21 rate, CC26 delay (ticks)
    uint8_t rev = 0;                          // CC91: reverb send (its highest value so far; 0 = off)
    int x880 = 0;                             // Konami function 0x880 (a second pan value; 0 at start)
    uint8_t vib_rate = 0x10, vib_delay = 0;
    int bend = 8192, bend_range = 2, fine = 0;
    // Envelope overrides (Konami functions 0x500-0x507): the voice's ADSR (ADSR1 | ADSR2 << 16)
    // is (wave ADSR & adsr_keep) | adsr_set.
    uint32_t adsr_keep = 0xFFFFFFFFu, adsr_set = 0;
    // Where notes start in their wave, in 16-byte blocks (Konami functions 0x680 / 0x681; a
    // program change sets 8, which skips the 8 silent blocks every wave begins with).
    uint16_t start = 8;
    // The instrument key, fixed at the program change as the driver does: program + the
    // sequence header's offset + bank select (CC32) x 128. A CC32 after it has no effect
    // until the next program change (the roll effect sets CC32 7 after selecting bank 1).
    uint16_t inst = 0;
    void program(uint8_t p, int hdr_prog) {
        prog = p; start = 8; adsr_keep = 0xFFFFFFFFu; adsr_set = 0;
        inst = (uint16_t)((p + hdr_prog + bank * 128) & 0x3FFF);
    }
    void reset_controllers() {
        expr = 127; bend = 8192; bend_range = 2; porta = false; porta_time = 0; last_key = -1;
        vib_depth = 0; vib_rate = 0x10;
        adsr_keep = 0xFFFFFFFFu; adsr_set = 0;
    }
};

struct Track {
    uint32_t p = 0, end = 0; double next = 0; uint8_t run = 0; bool done = false;
    struct Loop { uint32_t pos = 0; int count = 0; } loops[4];
    int depth = 0;
    int trim = 0;           // Konami function 0x802: a volume trim for this track's notes (signed 7-bit)
};

struct Seq {
    bool on = false;
    std::shared_ptr<Bank> bank;
    uint32_t id = 0, key = 0, serial = 0;
    std::vector<Track> tr;
    Chan ch[16];
    double tick = 0, ticks_per_sample = 0;
    uint32_t division = 480;
    float vol = 1.0f;
    int dist = 0;           // distance, 0 (close) .. 127 (0x43 / update: `a` bits 7-13)
    int angle = 0;          // direction, 64 units per turn, 0 ahead, 16 right (`a` bits 0-6; +32 when behind)
    int trim = 0;           // volume trim, signed 7-bit (`a` bits 14-20)
    int hdr_trim = 0;       // the sequence header's byte 7 (signed 7-bit)
    int hdr_prog = 0;       // its bytes 4-5 (int16): added to every program change
    int hdr3 = 0;           // its byte 3 (bit 0: every voice sends to the reverb, except in mode 10)
    int category = 0;       // header bits 17-19 (ducking)
    uint32_t flags = 0;     // header word 3 (bit 3: not affected by the global fade, 0x54)
    int extra_dist = 0;     // the random extra distance it started with
    int range = 0;          // `a` bits 21-27 (non-zero: no channel pan law gain)
    int duck_mode = -1, duck_from = 127, duck_cur = 127;   // the driver's per-sequence ducking state
    double shift = 0;       // semitones (0x46)
    // Instance rules (sequence header): byte 0 class, byte 1 priority, byte 6 instance limit.
    int cls = 0, prio = 0;
    uint64_t order = 0;     // start order (older = smaller)
    bool stopping = false;  // stopped or replaced: its voices only release
};

// kind 0 bank chain, 1 play, 2 reset (state load), 3 stop (0x44), 4 pitch (0x46), 5 update (others), 6 stop all (0x53)
struct Cmd { int kind = 0; uint32_t id = 0, key = 0, a = 0, c = 0; std::vector<std::shared_ptr<Bank>> banks; };   // (kind 7: reverb, a = mode | depth << 7)

uint32_t vlq(const std::vector<uint8_t>& d, uint32_t& p, uint32_t end) {
    uint32_t v = 0;
    while (p < end) { uint8_t c = d[p++]; v = (v << 7) | (c & 0x7F); if (!(c & 0x80)) break; }
    return v;
}

// `a` bits 7-13: distance, as a signed 8-bit value (doubled 7-bit field); a negative one
// means the source is behind (the driver then turns its pan a quarter). 0 = close.
int distance_of(uint32_t a) {
    int v = (int)((a >> 7) & 0x7F) << 1;
    if (v & 0x80) v = std::min(127, 256 - v);
    return v;
}
// `a` bits 0-6: direction; a negative distance (behind) turns it by half a turn.
int angle_of(uint32_t a) { int v = (int)(a & 0x7F); if (((a >> 13) & 1) != 0) v += 0x20; return v & 0x7F; }
int trim_of(uint32_t a) { int v = (int)((a >> 14) & 0x7F); return v & 0x40 ? v - 0x80 : v; }

// The driver's volume curves (Konami's sdlib; modelled by formulas, within a few units of
// its tables): volume v (0-127) -> SPU level 0-16383 is about quadratic; a negative trim
// blends towards a much steeper curve, a positive one towards a straight line.
double curve_a(int v) { double x = v / 127.0; return 16383.0 * x * x; }
double curve_b(int v) { return 16383.0 * std::pow(v / 127.0, 8.94); }
double trimmed(int v, int t) {
    if (t >= 0) return t * (double)v + (128 - t) * curve_a(v) / 128.0;
    return ((t + 128) * curve_a(v) + (-t) * curve_b(v)) / 128.0;
}
// Direction -> left / right levels. The driver's angle is (effect angle + channel pan CC10 +
// patch pan) * 16 in a 1024-step turn (CC10 64 = straight ahead, +16 = 90 deg right); its
// table is constant-power at the front, mirrored front / back, with the far side phase-
// inverted behind (used as an absolute value in stereo mode, as here). Modelled with the
// lateral position sin(angle) on a constant-power law.
void pan_levels(int units, float& l, float& r) {
    double th = (units & 0x3FF) * (2.0 * 3.14159265358979 / 1024.0);
    double x = std::sin(th);   // -1 left .. +1 right
    double q = 0.25 * 3.14159265358979 * (1.0 + x);
    l = (float)std::cos(q);
    r = (float)std::sin(q);
}

}  // namespace

// One of the driver's two VAG stream channels (commands 0xC0-0xDC; ambience and other
// streamed sounds): the EE reads the stream from the disc into its own memory, starts a
// channel with the address of its VAG header (0xCD), then feeds it chunks of 0x800 bytes
// per side (0xD2) as the driver's status allows. The driver keeps them in a ring of 16
// and copies each to a looping two-half SPU buffer when the voice has played the other
// half; the buffer starts silent, so a stream begins with 0x1000 bytes of silence (which
// the driver adds to the stream's length). Modelled on the played position, in bytes per
// side, as the driver reports it (`pos`); the audio comes from the chunks in order.
struct Stream {
    int state = 1;                   // the driver's: 1 idle, 2 starting, 3 ready, 4 playing, 5 paused
    bool stereo = false;             // VAG2: chunks of 0x800 left + 0x800 right
    bool play_req = false;           // 0xC3 (start once ready)
    uint32_t rate = 48000;           // header: sample rate
    uint32_t size = 0;               // header: data bytes (+0x1000 once started)
    uint32_t allowed = 0;            // chunks the EE may have fed by now (15 ahead of the player)
    uint32_t fed = 0, received = 0;  // chunks / bytes fed
    uint32_t refilled = 0;           // bytes copied to the SPU buffer (the driver's next-copy mark)
    double pos = 0;                  // bytes played per side, from the start (lead-in included)
    std::deque<std::vector<uint8_t>> ring;
    std::deque<int16_t> pcm[2];
    int h1[2] = {}, h2[2] = {};
    double frac = 0;
    float prev[2] = {}, cur[2] = {};
    // 0xD9: volume (7-bit, through the sdlib curve with the trim), pan angle, fade time.
    int vol = 0, trim = 0, pan = 0;
    float gain = 0, target = 0, fade_step = 0;
    void decode(const uint8_t* blk, int side);
};

void Stream::decode(const uint8_t* b, int side) {
    for (int k = 0; k < 0x800; k += 16) {
        int sh = b[k] & 15, f = std::min(4, b[k] >> 4);
        for (int i = 0; i < 28; i++) {
            int nib = (b[k + 2 + i / 2] >> ((i & 1) * 4)) & 15;
            if (nib >= 8) nib -= 16;
            int v = ((nib << 12) >> sh) + ((h1[side] * ADPCM_K[f][0] + h2[side] * ADPCM_K[f][1]) >> 6);
            v = std::clamp(v, -32768, 32767);
            h2[side] = h1[side];
            h1[side] = v;
            pcm[side].push_back((int16_t)v);
        }
    }
}

// The driver's music player (commands 0x80-0xA7): MTAF songs from BGM_2.DAT, which the
// driver decodes on the IOP and mixes into 48 kHz stereo frames of 256 samples for the
// SPU2's PCM input. The EE starts a song with the address of its 0x800-byte header
// (0x92), feeds it blocks (0x97; `hdr[0x60]` bytes each, one per frame: 0x110 per stereo
// track) into a 0x7000-byte ring as the driver's status allows, starts it (0x83) and
// stops it with a fade (0x84). Tracks are layers: per-track volume presets in the header
// (0x89 / 0xA6 pick one), per-track and master fades, and a gain per track category and
// mode (0xA1). Each track block is a 16-byte header (per side a start step row and a
// start sample) and 256 4-bit codes per side, decoded through a 32-row table of
// {delta, next row} (read from the disc's driver: see load_builtins).
struct Music {
    int state = 0;                      // the driver's: 0 idle, 3 ready, 4 playing, 5 paused, 6 stopping, -1 bad header
    bool running = false;               // producing frames (0x83)
    std::vector<uint8_t> hdr;           // 0x800 bytes
    uint32_t blk = 0, cap = 0;          // block bytes; ring capacity in blocks
    int loop_start = 0, loop_end = 0;   // blocks (hdr 0x58 / 0x5C >> 8)
    int total = 0, restart = 0;         // song position wrap (hdr 0x68 -> 0x64)
    std::deque<std::vector<uint8_t>> ring;
    uint32_t fed = 0, last_id = 0xFFFFFFFFu;
    int consumed_pos = 0, fed_pos = 0;  // positions with the loop applied (status)
    uint32_t frames = 0, decoded = 0;   // frames played / decoded (5.33 ms each: the fade clock)
    int song_pos = 0;
    int preset_next = -1;               // 0xA6: preset applied at the next start
    int mode = 0;                       // 0xA1
    struct Fade {
        int cur = 0, from = 0, to = 0;  // 0-0x3FFF
        double t0 = 0, dur = 1;         // ms on the frame clock
        void set(int target, double now, double ms) { from = cur; to = target; t0 = now; dur = std::max(1.0, ms); }
        void step(double now) { double f = std::clamp((now - t0) / dur, 0.0, 1.0); cur = (int)(from + (to - from) * f); }
    } master, track[8];
    bool active[8] = {};
    std::deque<int16_t> pcm[2];
    double frac = 0;
    float prev[2] = {}, cur2[2] = {};
    double now_ms() const { return decoded * 16.0 / 3.0; }
    static int level(int v) { return v ? (v << 7 | 0x7F) : 0; }
    // A 7-bit fade time (x100 ms; above 100 stretched x5, capped), as the driver's presets.
    static double preset_ms(int f) { if (f > 100) f = std::min(0xEB, (f - 100) * 5 + 100); return f * 100.0 + 1; }
    void preset(int n) {
        if (hdr.size() < 0x800 || n < 0 || n > 23) return;
        for (int i = 0; i < 8; i++) {
            const uint8_t* e = &hdr[0x128 + i * 0xE0 + n * 2];
            int v = (int8_t)e[0], f = (int8_t)e[1];
            if (!running) { track[i].cur = track[i].to = level(std::max(0, v)); continue; }
            if (f >= 0) track[i].set(level(std::max(0, v)), now_ms(), preset_ms(f));
            else { track[i].to = level(std::max(0, v)); }
        }
    }
};

// The SPU2's reverb, as both of its cores run it (the driver gives both the same setup,
// so one unit on the sum of their voices). The PS1-era algorithm: 32 registers (delays in
// 8-byte units, i.e. 4 samples, and signed coefficients) over a ring buffer, run at half
// the output rate; same-side and cross reflections through an IIR, four combs, two
// all-pass filters, then the effect volume (EVOL). The registers and work-area sizes are
// libsd's presets, read from the disc (see load_builtins).
struct Reverb {
    int16_t r[32] = {};             // dAPF1 dAPF2 vIIR vCOMB1-4 vWALL vAPF1 vAPF2 mLSAME mRSAME mLCOMB1 mRCOMB1
                                    // mLCOMB2 mRCOMB2 dLSAME dRSAME mLDIFF mRDIFF mLCOMB3 mRCOMB3 mLCOMB4 mRCOMB4
                                    // dLDIFF dRDIFF mLAPF1 mRAPF1 mLAPF2 mRAPF2 vLIN vRIN
    std::vector<float> buf;         // the work area, in samples
    uint32_t pos = 0;
    bool on = false;
    float evol = 0;                 // current effect volume (-1..1)
    float in_acc[2] = {};           // half-rate input (two output samples summed)
    float out_prev[2] = {}, out_cur[2] = {};
    int phase = 0;
    float& at(uint32_t off) { return buf[(pos + off) % buf.size()]; }
    float& at4(int16_t reg, int minus = 0) { return at((uint32_t)(uint16_t)reg * 4 + (uint32_t)buf.size() - (uint32_t)minus); }
    static float c(int16_t v) { return v / 32768.0f; }
    static float sat(float x) { return std::clamp(x, -1.0f, 32767.0f / 32768.0f); }
    void clear() { std::fill(buf.begin(), buf.end(), 0.0f); in_acc[0] = in_acc[1] = 0; out_prev[0] = out_prev[1] = out_cur[0] = out_cur[1] = 0; phase = 0; }
    void tick(float inl, float inr) {   // one half-rate step
        if (buf.empty()) { out_cur[0] = out_cur[1] = 0; return; }
        enum { dAPF1, dAPF2, vIIR, vCOMB1, vCOMB2, vCOMB3, vCOMB4, vWALL, vAPF1, vAPF2, mLSAME, mRSAME, mLCOMB1, mRCOMB1,
               mLCOMB2, mRCOMB2, dLSAME, dRSAME, mLDIFF, mRDIFF, mLCOMB3, mRCOMB3, mLCOMB4, mRCOMB4, dLDIFF, dRDIFF,
               mLAPF1, mRAPF1, mLAPF2, mRAPF2, vLIN, vRIN };
        float lin = c(r[vLIN]) * inl, rin = c(r[vRIN]) * inr;
        float iir = c(r[vIIR]), wall = c(r[vWALL]);
        float ls = (lin + at4(r[dLSAME]) * wall - at4(r[mLSAME], 1)) * iir + at4(r[mLSAME], 1);
        float rs = (rin + at4(r[dRSAME]) * wall - at4(r[mRSAME], 1)) * iir + at4(r[mRSAME], 1);
        float ld = (lin + at4(r[dRDIFF]) * wall - at4(r[mLDIFF], 1)) * iir + at4(r[mLDIFF], 1);
        float rd = (rin + at4(r[dLDIFF]) * wall - at4(r[mRDIFF], 1)) * iir + at4(r[mRDIFF], 1);
        at4(r[mLSAME]) = sat(ls); at4(r[mRSAME]) = sat(rs); at4(r[mLDIFF]) = sat(ld); at4(r[mRDIFF]) = sat(rd);
        float lo = c(r[vCOMB1]) * at4(r[mLCOMB1]) + c(r[vCOMB2]) * at4(r[mLCOMB2]) + c(r[vCOMB3]) * at4(r[mLCOMB3]) + c(r[vCOMB4]) * at4(r[mLCOMB4]);
        float ro = c(r[vCOMB1]) * at4(r[mRCOMB1]) + c(r[vCOMB2]) * at4(r[mRCOMB2]) + c(r[vCOMB3]) * at4(r[mRCOMB3]) + c(r[vCOMB4]) * at4(r[mRCOMB4]);
        auto apf = [&](float x, int16_t m, int16_t d, float v) {
            uint32_t off = ((uint32_t)(uint16_t)m * 4 + (uint32_t)buf.size() * 2 - (uint32_t)(uint16_t)d * 4) % (uint32_t)buf.size();
            float old = at(off);
            float y = x - v * old;
            at4(m) = sat(y);
            return y * v + old;
        };
        lo = apf(lo, r[mLAPF1], r[dAPF1], c(r[vAPF1])); ro = apf(ro, r[mRAPF1], r[dAPF1], c(r[vAPF1]));
        lo = apf(lo, r[mLAPF2], r[dAPF2], c(r[vAPF2])); ro = apf(ro, r[mRAPF2], r[dAPF2], c(r[vAPF2]));
        out_cur[0] = sat(lo); out_cur[1] = sat(ro);
        pos = (pos + 1) % (uint32_t)buf.size();
    }
    // Half-band low-pass (31-tap windowed sinc, cutoff a quarter of the output rate) on the
    // way to and from the half rate, as the SPU2 band-limits its reverb.
    static constexpr int NT = 31;
    float hin[2][NT] = {}, hout[2][NT] = {};
    int hi = 0, ho = 0;
    static const float* taps() {
        static float h[NT];
        static bool init = false;
        if (!init) {
            double sum = 0;
            for (int k = 0; k < NT; k++) {
                double n = k - (NT - 1) / 2.0, x = 3.14159265358979 * n / 2.0;
                double sinc = n == 0 ? 1.0 : std::sin(x) / x;
                double w = 0.42 - 0.5 * std::cos(2 * 3.14159265358979 * k / (NT - 1)) + 0.08 * std::cos(4 * 3.14159265358979 * k / (NT - 1));
                h[k] = (float)(sinc * w); sum += h[k];
            }
            for (float& x : h) x = (float)(x / sum);
            init = true;
        }
        return h;
    }
    // Adds the wet signal for one output sample (input: the reverb sends of that sample).
    void sample(float il, float ir, float& ol, float& orr) {
        const float* h = taps();
        hin[0][hi] = il; hin[1][hi] = ir;
        hi = (hi + 1) % NT;
        if (++phase == 2) {   // decimate: filtered input -> one half-rate step
            phase = 0;
            float in[2] = {};
            for (int k = 0; k < NT; k++) { int j = (hi + k) % NT; in[0] += hin[0][j] * h[k]; in[1] += hin[1][j] * h[k]; }
            tick(in[0], in[1]);
            hout[0][ho] = out_cur[0]; hout[1][ho] = out_cur[1];
            ho = (ho + 1) % NT;
        }
        // interpolate: the half-rate outputs as a zero-stuffed stream through the same filter (x2)
        float y[2] = {};
        for (int k = 0; k < NT; k++) {
            int lag = NT - 1 - k;              // samples back at the full rate
            if (lag < phase || ((lag - phase) & 1)) continue;   // (only the non-zero, half-rate samples)
            int m = (lag - phase) / 2;         // half-rate samples back
            if (m >= NT) continue;
            int j = ((ho - 1 - m) % NT + NT) % NT;
            y[0] += hout[0][j] * h[k]; y[1] += hout[1][j] * h[k];
        }
        ol += y[0] * 2.0f * evol;
        orr += y[1] * 2.0f * evol;
    }
};

struct SoundDriver {
    // Shared with the emulation thread.
    std::mutex mtx;
    std::vector<Cmd> pending;
    std::vector<std::pair<uint32_t, uint32_t>> load_log;   // {sector, c} of the bank loads, oldest first (savestates)
    std::atomic<uint64_t> se_played{0}, se_missing{0};
    uint64_t banks_loaded = 0;

    // Synthesis state (audio thread, or the emulation thread in WAV mode).
    double rate = 48000;
    // Loaded banks, oldest first. A new bank replaces the one of its type (IPSQ header
    // word 3: 0 shared, 0xFFFF characters / weapons, 0xFFFE mode, 1 stage). Effect IDs
    // and instruments resolve to the most recently loaded bank that has them.
    std::vector<std::shared_ptr<Bank>> banks;
    std::shared_ptr<Bank> dir[4096];
    std::map<uint32_t, std::pair<std::shared_ptr<Bank>, uint32_t>> insts;   // (bank * 2) << 8 | prog * 2 -> patch
    // The driver's instrument registry, (bank * 2) << 8 | prog * 2 -> (slot, TPAT index), and
    // the bank in each of its 6 slots (by header type: 0-3 -> 0-3, 0xFFFE -> 4, 0xFFFF -> 5).
    // As in the driver it is never cleared when a bank replaces another of its type: the new
    // bank registers its own instruments, and a key only the old bank had keeps its index,
    // which now picks the new bank's instrument at that index (some effects rely on that).
    std::map<uint32_t, std::pair<int, uint32_t>> reg;
    std::shared_ptr<Bank> slot_bank[6];
    Seq seqs[MAX_SEQS];
    uint32_t seq_table[MAX_SEQS * 2] = {};   // the running-effects table for the status block (snapshot, under mtx)
    Voice voices[MAX_VOICES];
    uint64_t age = 0, seq_order = 0;
    int peak_voices = 0;
    uint64_t inst_missing = 0, notes_dropped = 0;
    std::map<uint32_t, uint64_t> missing_ids;
    // The driver's built-in waveforms (6 one-block looping waves it puts in SPU RAM), used for
    // programs no bank provides; read from the disc's MODNCD.IPK (see load_builtins).
    std::shared_ptr<Bank> builtin;
    bool builtin_tried = false;
    std::vector<int16_t> mtaf_table;    // the driver's MTAF ADPCM table: 32 x 16 x {delta, next row x 16}
    std::vector<int8_t> mtaf_gain;      // its per-category / mode track gains (16 x 16)
    std::vector<int8_t> duck_table;     // the driver's ducking levels: [mode * 8 + category] (0-127)
    std::vector<int16_t> key_pitch;     // its per-key pitch offsets (16, 1/128 semitone; key & 15, class != 0)
    std::vector<uint8_t> pan_map;       // its CC10 / 0x880 -> angle table (image 0x28A44, 0x1100 bytes)
    std::vector<int16_t> surround_pan;  // its matrix-surround pan table: 512 x {left, right} (image 0x28280)
    // The pan mode (EE command 0x04 sub 4 / 5, the game's surround setting): the surround
    // table instead of the stereo fold, and its signs kept (sounds behind phase-inverted).
    bool pan_surround = false, pan_signed = false;
    std::vector<int16_t> sd_curve_a, sd_curve_b, sd_pan;   // sdlib's volume curves and pan law (128 each)
    // The driver's levels for a voice: volume (0-127) through sdlib's curve with the trim,
    // and the left / right pan gains (0-16383) for an angle in 1024ths of a turn.
    double curve(int v, int t) const;
    void pan_gains(int units, float& l, float& r) const;
    int pan_offset(int cc10, int x) const;
    std::vector<int16_t> rev_presets;   // libsd's reverb presets: 10 modes x 32 registers
    std::vector<uint32_t> rev_sizes;    // and their work-area sizes (8-byte units)
    // Reverb state (audio thread). The driver's mode (command 0x06 -> its 0x51: 10 = libsd's
    // studio C with only CC91 channels sending), the mode sdlib last applied (it reconfigures
    // and clears the buffer when it changes; libsd rejects modes >= 10 and keeps the old
    // registers), and the EVOL ramp (to depth << 8, 7/8 of the way left per 10 ms).
    // Ducking (EE command 0x04 0x0C-0x12 -> the driver's mode; 0x0C / 0x0D also start a
    // 501 ms crossfade): every effect's volume x table[mode][its category] / 128, the
    // category being header bits 17-19. Times on the output clock, in ms.
    int duck_mode = 0;
    uint32_t rng = 0x2545F491u;   // (the random extra distance)
    double clock_ms = 0, duck_t0 = 0, duck_t1 = 0;
    // The global effects fade (command 0x54: level bits 0-6, time bits 7-13 x 100 ms), for
    // effects without header flag bit 3; 0-0x3FFF.
    double fade_t0 = 0, fade_t1 = 0;
    int fade_from = 0x3FFF, fade_to = 0x3FFF;
    float fade_level() const {
        if (clock_ms >= fade_t1 || fade_t1 <= fade_t0) return fade_to / 16383.0f;
        return (float)(fade_from + (fade_to - fade_from) * (clock_ms - fade_t0) / (fade_t1 - fade_t0)) / 16383.0f;
    }
    int duck_level(Seq& q);
    Reverb rev;
    int rev_drv_mode = 0, rev_sdlib_mode = -1, rev_pend_mode = -1, rev_pend_depth = 0;
    float rev_target = 0, rev_delta = 0, rev_tick = 0;
    // EE command 0x04 sub 6 / 7: effects can't / can change the reverb depth. The game locks it at
    // boot for good, so only its own command 0x06 sets the depth (the chaff's effect asks for 127).
    bool rev_locked = false;
    void reverb_set(int mode, int depth);
    void load_builtins(Iso& iso);

    // Output.
    bool live = false;
    std::thread th;
    std::atomic<bool> stop{false};
    std::string device_info;
    std::FILE* wav = nullptr;
    uint64_t wav_frames = 0;
    std::vector<float> scratch;
    std::vector<float> wet;   // the reverb sends of the buffer being rendered

    // VAG streams (their own lock: commands and status come from the emulation thread).
    Stream streams[2];
    std::mutex smtx;
    void render_streams(float* out, int frames);
    Music music;
    void music_frame();

    void rebuild();
    void apply(Cmd& c);
    bool matches(const Seq& s, const Cmd& c) const;
    void stop_seq(int si);
    void start_se(const Cmd& c);
    void konami(int si, Seq& s, Track& t, int ch, uint32_t key, int value);
    void seq_event(int si, Seq& s, Track& t);
    void note_on(int si, Seq& s, int ch, int key, int vel, int track);
    void note_off(int si, int ch, int key);
    void update_pitch(int si, int ch);
    void voice_pitch(Voice& v);
    static void porta_from(const Chan& c, int key, int& off, int& step);
    void driver_tick();
    double tick_samples = 0;
    void render(float* out, int frames);   // stereo interleaved
    void audio_thread();
};

static int bank_slot(uint32_t type) {
    int t = (int16_t)(type & 0xFFFF);
    if (t >= 0 && t < 4) return t;
    if (t < 0 && t >= -4) return t + 6;
    return 0;
}

// sdlib's effect setting (export 14) for both cores: a new mode reconfigures (buffer
// cleared, EVOL ramping up from 0); the same mode only ramps EVOL to the new depth.
void SoundDriver::reverb_set(int mode, int depth) {
    if (rev_presets.empty()) { rev_pend_mode = mode; rev_pend_depth = depth; return; }   // (before the first bank: the tables come with it)
    float target = (float)((int8_t)(depth & 0xFF) * 256) / 32768.0f;
    if (mode != rev_sdlib_mode) {
        rev_sdlib_mode = mode;
        if (mode >= 0 && mode < 10 && !rev_presets.empty()) {
            std::memcpy(rev.r, &rev_presets[mode * 32], 64);
            size_t n = (size_t)rev_sizes[mode] * 4;
            rev.buf.assign(std::max<size_t>(n, 64), 0.0f);
            rev.pos = 0;
            rev.on = mode != 0;
        }
        rev.clear();
        rev.evol = 0;
        rev_target = target;
        rev_delta = target;
    } else if (target != rev_target) {
        rev_delta = target - rev.evol;
        rev_target = target;
    }
}

// sdlib's volume curve (export 17): v = 0-127, t = the trim (-128..255) blending the
// square-ish curve A towards a straight line (t > 0) or the steeper curve B (t < 0).
double SoundDriver::curve(int v, int t) const {
    v = std::clamp(v, 0, 127);
    if (sd_curve_a.empty()) return trimmed(v, t);
    if (t >= 0) return t * v + ((128 - t) * sd_curve_a[v] >> 7);
    return ((t + 128) * sd_curve_a[v] >> 7) + ((-t) * sd_curve_b[v] >> 7);
}

// The driver's channel-pan offset (FUN at 0x11820): CC10 and the 0x880 value -> an angle
// in 1024ths of a turn through its table (CC10 64 = 0; 127 = a quarter turn right).
int SoundDriver::pan_offset(int p1, int p2) const {
    if (pan_map.empty()) return (p1 - 64) * 16;
    auto at = [&](int i) { return (int)pan_map[(size_t)std::clamp(i, 0, (int)pan_map.size() - 1)]; };
    if (p1 > 0x3F) {
        if (p1 == 0x40) return p2 >= 0x41 ? 0x200 : 0;
        if (p2 == 0x40) return 0x100;
        if (p2 < 0x40) return at(p2 * 0x40 + p1);
        return at((0x7F - p1) * 0x40 + p2) + 0x100;
    }
    if (p2 == 0x40) return 0x700;
    if (p2 < 0x40) return 0x800 - at(0x7F + p2 * 0x40 - p1);   // (the same table, indexed from 0x28AC3)
    return 0x700 - at(p1 * 0x40 + p2);
}

// The driver's stereo pan (FUN at 0x11540, stereo mode): the angle folded to a position
// 0-127 (front 64, right 127, behind back to the middle, left 0), then sdlib's pan law
// (export 18): left = law[p], right = law[127 - p].
// In surround mode (FUN at 0x11540 with its mode bit 0) the angle indexes a table instead:
// 512 steps for the right half-turn, mirrored for the left; behind, one side is negative,
// which the driver keeps (SPU phase inversion) once the game asked for surround (0x4A 4).
void SoundDriver::pan_gains(int units, float& l, float& r) const {
    if (pan_surround && !surround_pan.empty()) {
        auto side = [&](int ch) {
            int g;
            if (!(units & 0x200)) g = surround_pan[(units & 0x1FF) * 2 + ch];
            else g = -surround_pan[(0x400 - (units & 0x3FF)) * 2 + (ch ^ 1)];
            if (units & 0x400) g = -g;
            if (!pan_signed) g = std::abs(g);
            return g / 16383.0f;
        };
        l = side(0); r = side(1);
        return;
    }
    if (sd_pan.empty()) { pan_levels(units, l, r); return; }
    if (units < 0) units += 3;
    int a = (units >> 2) & 0xFF, p;
    if (a < 0x40) p = a + 0x40;
    else if (a < 0xC0) p = (int8_t)(uint8_t)(-0x41 - a);
    else p = a - 0xC0;
    p = std::clamp(p, 0, 127);
    l = sd_pan[p] / 16383.0f;
    r = sd_pan[127 - p] / 16383.0f;
}

// The driver's per-sequence ducking level (FUN at 0xA36C): a mode change starts from the
// level it had; inside the crossfade window it moves linearly to the new mode's level.
int SoundDriver::duck_level(Seq& q) {
    if (duck_table.empty()) return 127;
    int target = duck_table[(duck_mode & 7) * 8 + (q.category & 7)];
    if (q.duck_mode != duck_mode) { q.duck_mode = duck_mode; q.duck_from = q.duck_cur; }
    if (clock_ms < duck_t1 && duck_t0 < duck_t1)
        q.duck_cur = q.duck_from + (int)((target - q.duck_from) * (clock_ms - duck_t0) / (duck_t1 - duck_t0));
    else q.duck_cur = target;
    return q.duck_cur;
}

void SoundDriver::rebuild() {
    for (auto& d : dir) d.reset();
    for (auto& b : banks)
        for (uint32_t id = 0; id < b->tseq.size() && id < 4096; id++)
            if (b->tseq[id] != 0x00FFFFFFu) dir[id] = b;
    insts.clear();
    for (auto& [key, at] : reg) {
        const auto& b = slot_bank[at.first];
        if (!b || at.second >= b->insts.size()) continue;   // (past the new bank's list: nothing)
        uint32_t patch = b->insts[at.second].patch;
        if (patch < b->patches.size()) insts[key] = {b, patch};
    }
}

bool SoundDriver::matches(const Seq& s, const Cmd& c) const {
    if (!s.on) return false;
    if (c.c) return s.serial == c.c;   // by the serial the game gave at play time
    return s.id == c.id && (c.key == 0 || s.key == c.key);
}

void SoundDriver::stop_seq(int si) {
    seqs[si].stopping = true;
    for (auto& v : voices) if (v.on && v.seq == si) v.env.release();
    for (auto& t : seqs[si].tr) t.done = true;
}

void SoundDriver::apply(Cmd& c) {
    switch (c.kind) {
        case 0:
            for (auto& nb : c.banks) {
                banks.erase(std::remove_if(banks.begin(), banks.end(), [&](const std::shared_ptr<Bank>& b) { return b->type == nb->type; }),
                            banks.end());
                banks.push_back(nb);
                if (rev_pend_mode >= 0 && !rev_presets.empty()) { int pm = rev_pend_mode; rev_pend_mode = -1; reverb_set(pm, rev_pend_depth); }
                int sl = bank_slot(nb->type);
                slot_bank[sl] = nb;
                for (uint32_t i = 0; i < nb->insts.size(); i++)
                    reg[(uint32_t)(nb->insts[i].bank & 0xFE) << 8 | (nb->insts[i].prog & 0xFE)] = {sl, i};
            }
            rebuild();
            break;
        case 1: start_se(c); break;
        case 10: {  // the global effects fade
            fade_from = (int)(fade_level() * 16383.0f + 0.5f);
            int v = (int)(c.a & 0x7F);
            fade_to = v ? (v << 7 | 0x7F) : 0;
            fade_t0 = clock_ms;
            fade_t1 = clock_ms + ((c.a >> 7) & 0x7F) * 100.0 + 1;
            break;
        }
        case 9: {   // (savestate) reverb and ducking modes
            int drv = (int)(c.a & 0xFF), sd = (int8_t)((c.a >> 8) & 0xFF), depth = (int)((c.a >> 16) & 0xFF);
            rev_drv_mode = drv;
            duck_mode = (int)(c.a >> 24) & 7;
            if ((c.a >> 29) & 1) { pan_surround = (c.a >> 27) & 1; pan_signed = (c.a >> 28) & 1; }   // (layout 3 on)
            rev_sdlib_mode = -1;
            if (sd >= 10) reverb_set(drv == 10 ? 4 : drv, depth);   // (libsd kept the previous mode's registers)
            if (sd >= 0) reverb_set(sd, depth);
            break;
        }
        case 8: {   // ducking mode (EE command 0x04 0x0C-0x12), the pan mode (4 / 5) or the reverb lock (6 / 7)
            static const int modes[7] = {4, 0, 0, 1, 2, 3, 4};
            uint32_t sub = c.a;
            if (sub == 4 || sub == 5) { pan_surround = pan_signed = sub == 4; break; }
            if (sub == 6 || sub == 7) { rev_locked = sub == 6; break; }
            if (sub >= 0x0C && sub <= 0x12) duck_mode = modes[sub - 0x0C];
            if (sub == 0x0C || sub == 0x0D) { duck_t0 = clock_ms; duck_t1 = clock_ms + 501; }
            break;
        }
        case 7: {   // the driver's 0x51 (EE command 0x06): mode (10 -> libsd's 4) and depth
            int m = (int)(c.a & 0x7F), depth = (int)((c.a >> 7) & 0x7F);
            rev_drv_mode = m & 15;
            reverb_set(rev_drv_mode == 10 ? 4 : m, depth);
            break;
        }
        case 2:   // (state load: the banks are loaded again after this, from a clean registry)
            for (auto& s : seqs) s = Seq{};
            for (auto& v : voices) v = Voice{};
            banks.clear();
            reg.clear();
            for (auto& b : slot_bank) b.reset();
            rebuild();
            break;
        case 3:
            for (int i = 0; i < MAX_SEQS; i++) if (matches(seqs[i], c)) stop_seq(i);
            break;
        case 6:
            for (int i = 0; i < MAX_SEQS; i++) if (seqs[i].on) stop_seq(i);
            break;
        case 4: {
            int v = (int)(c.a & 0x3FFF);
            if (v & 0x2000) v -= 0x4000;
            for (int i = 0; i < MAX_SEQS; i++)
                if (matches(seqs[i], c)) { seqs[i].shift = v / 128.0; for (int ch = 0; ch < 16; ch++) update_pitch(i, ch); }
            break;
        }
        case 5:
            for (auto& s : seqs)
                if (matches(s, c) && !(s.flags & 2)) {   // (header flag 2: no updates; 8 keeps the distance, 16 the direction)
                    if (!(s.flags & 8)) s.dist = distance_of(c.a);
                    if (!(s.flags & 16)) s.angle = angle_of(c.a);
                    s.trim = trim_of(c.a);
                    s.range = (int)((c.a >> 21) & 0x7F);
                }
            break;
    }
}

void SoundDriver::start_se(const Cmd& c) {
    const std::shared_ptr<Bank>& bank = dir[c.id & 0xFFF];
    const uint8_t* h = bank ? bank->sequence(c.id) : nullptr;
    if (!h) { se_missing++; missing_ids[c.id]++; return; }
    // Instance limit (as the driver): class 0 counts running instances of the same ID and
    // replaces the oldest when the limit is reached; another class counts the same class
    // and key and replaces the lowest priority one (then the oldest), unless the new one has
    // a lower priority than every candidate (then it doesn't play).
    const int cls = h[0], prio = (int8_t)h[1], limit = h[6] ? h[6] : 1;
    int count = 0, victim = -1;
    for (int i = 0; i < MAX_SEQS; i++) {
        const Seq& o = seqs[i];
        if (!o.on || o.stopping) continue;
        if (cls == 0 ? !(o.cls == 0 && o.id == c.id) : !(o.cls == cls && o.key == c.key)) continue;
        count++;
        bool better = victim < 0 ? (cls == 0 || o.prio <= prio)
                                 : (cls == 0 ? o.order < seqs[victim].order
                                             : (o.prio < seqs[victim].prio || (o.prio == seqs[victim].prio && o.order < seqs[victim].order)));
        if (better) victim = i;
    }
    if (count >= limit) {
        if (victim < 0 || prio < seqs[victim].prio) return;
        stop_seq(victim);
    }
    int si = -1;
    for (int i = 0; i < MAX_SEQS; i++) if (!seqs[i].on) { si = i; break; }
    if (si < 0) return;
    Seq& s = seqs[si];
    s = Seq{};
    s.on = true;
    s.bank = bank;
    s.id = c.id;
    s.key = c.key;
    s.serial = c.c;
    s.vol = h[2] / 127.0f;
    s.cls = cls;
    s.prio = prio;
    s.order = ++seq_order;
    {   // Header flags: bit 3 = no distance (2D), bit 4 = no direction, bits 12-15 = a random
        // extra distance at start (the driver: rnd % n * (127 - distance) * 14 / 127).
        uint32_t fl = u32(h + 12);
        if (!(fl & 8)) {
            s.dist = distance_of(c.a);
            int n = (int)((fl >> 12) & 15);
            if (n && s.dist < 0x71) {
                rng = rng * 1103515245u + 12345u;
                s.extra_dist = (int)(((int)((rng >> 16) % (uint32_t)n) * (0x7F - s.dist) * 14) / 0x7F) & 0x7F;
            }
        }
        if (!(fl & 16)) s.angle = angle_of(c.a);
        s.range = (int)((c.a >> 21) & 0x7F);
    }
    s.trim = trim_of(c.a);
    s.hdr_trim = (int8_t)(h[7] << 1) >> 1;
    s.hdr_prog = (int16_t)(h[4] | h[5] << 8);
    s.hdr3 = h[3];
    // An effect of a class other than 0 starts with a pitch offset picked by its key's low
    // 4 bits (the driver's table: small detunings, so repeated effects vary).
    if (h[0] != 0 && key_pitch.size() == 16) s.shift = key_pitch[c.key & 15] / 128.0;
    s.category = (h[14] >> 1) & 7;
    s.flags = u32(h + 12);
    const auto& d = bank->d;
    uint32_t m = (uint32_t)(h - d.data()) + 16;
    uint16_t ntrk = be16(&d[m + 10]);
    s.division = std::max<uint16_t>(1, be16(&d[m + 12]));
    s.ticks_per_sample = s.division * 1e6 / (500000.0 * rate);   // (120 bpm until a tempo event)
    uint32_t o = m + 8 + be32(&d[m + 4]);
    for (uint16_t k = 0; k < ntrk && o + 8 <= bank->samples; k++) {
        if (std::memcmp(&d[o], "MTrk", 4) != 0) break;
        uint32_t len = be32(&d[o + 4]);
        Track t;
        t.p = o + 8;
        t.end = std::min<uint32_t>(o + 8 + len, bank->samples);
        t.next = vlq(d, t.p, t.end);
        s.tr.push_back(t);
        o += 8 + len;
    }
    se_played++;
}

// Konami's controller functions: CC30 / CC62 select a function number, CC102-117 call
// number + (CC - 102) with the controller value (CC31 calls the number itself).
void SoundDriver::konami(int si, Seq& s, Track& t, int ch, uint32_t key, int value) {
    Chan& c = s.ch[ch];
    auto field = [&](uint32_t mask, uint32_t v) { c.adsr_keep &= ~mask; c.adsr_set = (c.adsr_set & ~mask) | (v & mask); };
    switch (key) {
        // Envelope overrides, in SPU register layout (ADSR1 low half, ADSR2 high half);
        // rates are given as "higher = faster" and stored inverted.
        case 0x500: field(0x00007F00u, (uint32_t)(0x7F - value) << 8); break;    // attack rate
        case 0x501: field(0x00008000u, (uint32_t)value << 15); break;             // attack mode
        case 0x502: field(0x000000F0u, (uint32_t)(0x0F - value) << 4); break;     // decay rate
        case 0x503: field(0x0000000Fu, (uint32_t)value); break;                   // sustain level
        case 0x504: field(0x1FC00000u, (uint32_t)(0x7F - value) << 22); break;    // sustain rate
        case 0x505: field(0xC0000000u, (uint32_t)value << 30); break;             // sustain mode / direction
        case 0x506: field(0x001F0000u, (uint32_t)(0x1F - value) << 16); break;    // release rate
        case 0x507: field(0x00200000u, (uint32_t)value << 21); break;             // release mode
        case 0x400: {   // change the key of the channel's notes to `value` (sliding, with portamento)
            int off = 0, step = 0;
            porta_from(c, value, off, step);
            for (auto& v : voices)
                if (v.on && v.seq == si && v.chan == ch) {
                    v.note = value;
                    v.porta_off = off; v.porta_step = step; v.porta_count = c.porta_time;
                }
            c.last_key = (int8_t)value;
            update_pitch(si, ch);
            break;
        }
        case 0x15: c.vib_rate = (uint8_t)value; break;    // (as CC21)
        case 0x880: c.x880 = value & 0x7F; break;
        case 0x802: t.trim = (int8_t)(value << 1) >> 1; break;   // (footsteps 0x3C0-0x3C5 on every map: -16)
        case 0x1A: c.vib_delay = (uint8_t)value; break;   // (as CC26)
        case 0x680: c.start = (uint16_t)((c.start & 0x3F80) | (value & 0x7F)); break;          // sample start (low 7 bits)
        case 0x681: c.start = (uint16_t)((c.start & 0x007F) | ((value & 0x7F) << 7)); break;   // (high 7 bits)
        case 0x3200:   // loop start
            if (t.depth < 4) t.loops[t.depth++] = Track::Loop{t.p, 0};
            break;
        case 0x3280:   // loop end: repeat `value` more times (0: forever)
            if (t.depth > 0) {
                Track::Loop& l = t.loops[t.depth - 1];
                l.count++;
                if (value != 0 && l.count > value) t.depth--;
                else t.p = l.pos;
            }
            break;
        default: break;   // (others: random pitch / volume, priorities ... not yet)
    }
}

void SoundDriver::seq_event(int si, Seq& s, Track& t) {
    const auto& d = s.bank->d;
    if (t.p >= t.end) { t.done = true; return; }
    uint8_t st = d[t.p];
    if (st & 0x80) { t.p++; if (st < 0xF0) t.run = st; }
    else st = t.run;
    if (st == 0xFF) {
        uint8_t type = t.p < t.end ? d[t.p++] : 0x2F;
        uint32_t len = vlq(d, t.p, t.end);
        if (type == 0x51 && len >= 3 && t.p + 3 <= t.end) {
            uint32_t us = (uint32_t)d[t.p] << 16 | d[t.p + 1] << 8 | d[t.p + 2];
            if (us) s.ticks_per_sample = s.division * 1e6 / ((double)us * rate);
        }
        t.p += len;
        if (type == 0x2F) { t.done = true; return; }
    } else if (st == 0xF0 || st == 0xF7) {
        t.p += vlq(d, t.p, t.end);   // (Konami SysEx 7D 20 / 7D 21 ...: not used yet)
    } else {
        int ch = st & 15, kind = st & 0xF0;
        int a = t.p < t.end ? d[t.p++] : 0, b = 0;
        if (kind != 0xC0 && kind != 0xD0) b = t.p < t.end ? d[t.p++] : 0;
        Chan& c = s.ch[ch];
        switch (kind) {
            case 0x80: note_off(si, ch, a); break;
            case 0x90: if (b) note_on(si, s, ch, a, b, (int)(&t - s.tr.data())); else note_off(si, ch, a); break;
            case 0xB0:
                switch (a) {
                    case 1: c.vib_depth = (int8_t)b; break;
                    case 91:   // reverb send; a higher value also sets the reverb depth (sdlib, both cores), unless locked
                        if (b == 0) c.rev = 0;
                        else if (b > c.rev) {
                            c.rev = (uint8_t)b;
                            if (!(s.hdr3 & 1) && !rev_locked) reverb_set(rev_drv_mode, b);
                        }
                        break;
                    case 5: c.porta_time = (int8_t)b; break;
                    case 21: c.vib_rate = (uint8_t)b; break;
                    case 26: c.vib_delay = (uint8_t)b; break;
                    case 7: c.vol = (uint8_t)b; break;
                    case 10: c.pan = (uint8_t)b; break;
                    case 11: c.expr = (uint8_t)b; break;
                    case 30: c.sel_hi = (uint8_t)b; break;
                    case 31: konami(si, s, t, ch, (uint32_t)c.sel_hi << 7 | c.sel_lo, b); break;
                    case 32: c.bank = (uint8_t)b; break;
                    case 38:   // RPN data (this driver's data entry): 0 bend range, 2 fine tune
                        if (c.rpn_m == 0 && c.rpn_l == 0) { c.bend_range = b; update_pitch(si, ch); }
                        else if (c.rpn_m == 0 && c.rpn_l == 2) { c.fine = b - 64; update_pitch(si, ch); }
                        break;
                    case 62: c.sel_lo = (uint8_t)b; break;
                    case 65: c.porta = (b & 0x40) != 0; break;
                    case 84: c.last_key = (int8_t)b; break;
                    case 100: c.rpn_l = (uint8_t)b; break;
                    case 101: c.rpn_m = (uint8_t)b; break;
                    case 120: case 123:
                        for (auto& v : voices) if (v.on && v.seq == si && v.chan == ch) v.env.release();
                        break;
                    case 121: c.reset_controllers(); update_pitch(si, ch); break;
                    default:
                        if (a >= 102 && a <= 117) konami(si, s, t, ch, ((uint32_t)c.sel_hi << 7 | c.sel_lo) + (uint32_t)(a - 102), b);
                        break;   // (CC 1, 64, 91 ...: not yet)
                }
                break;
            case 0xC0: c.program((uint8_t)a, s.hdr_prog); break;   // (as the driver: also resets the envelope overrides)
            case 0xE0: c.bend = a | b << 7; update_pitch(si, ch); break;
            default: break;
        }
    }
    if (t.done || t.p >= t.end) { t.done = true; return; }
    t.next += vlq(d, t.p, t.end);
}

void SoundDriver::note_on(int si, Seq& s, int ch, int key, int vel, int track) {
    Chan& c = s.ch[ch];
    // The instrument: the channel's key (bank select, program) in the registry. A key no
    // bank provides gets the driver's fallback by its program: 0-5 the matching built-in
    // waveform, 6-126 built-in waveform 0, 127 the noise generator.
    auto it = c.inst < 0x1000 ? insts.find((uint32_t)((c.inst >> 7) * 2 & 0xFF) << 8 | (uint32_t)((c.inst & 0x7F) * 2))
                              : insts.end();
    const Patch* p = nullptr;
    const Wave* w = nullptr;
    std::shared_ptr<Bank> bank;
    uint32_t start = 0;
    int fallback = -1;   // built-in waveform number, 6 = noise
    if (it != insts.end()) {
        bank = it->second.first;
        p = &bank->patches[it->second.second];
        if (p->wave >= bank->waves.size()) return;
        w = &bank->waves[p->wave];
        start = bank->wave_data(*w) + (uint32_t)c.start * 16;
        if (start + 16 > bank->d.size()) return;
    } else {
        int prog = c.inst & 0x7F;
        fallback = prog == 127 ? 6 : prog < 6 ? prog : 0;
        inst_missing++;
        if (!builtin) return;
        bank = builtin;
        start = fallback < 6 ? (uint32_t)fallback * 16 : 0;
    }
    // The voice, as the driver picks it: channels are monophonic (no sequence here switches
    // one to poly), so a note takes over its channel's voice; else a free voice; else the
    // sounding (not releasing) voice of the lowest-priority effect below this one's; else
    // the note doesn't play.
    int vi = -1, free_vi = -1, steal = -1, steal_prio = s.prio;
    for (int i = 0; i < MAX_VOICES; i++) {
        const Voice& o = voices[i];
        if (o.on && o.seq == si && o.chan == ch) { vi = i; break; }
        if (!o.on) { if (free_vi < 0) free_vi = i; }
        else if (o.env.phase < 3 && seqs[o.seq].prio < steal_prio) { steal_prio = seqs[o.seq].prio; steal = i; }
    }
    if (vi < 0) vi = free_vi >= 0 ? free_vi : steal;
    if (vi < 0) { notes_dropped++; return; }
    Voice& v = voices[vi];
    v = Voice{};
    v.on = true;
    v.seq = si; v.chan = ch; v.key = key; v.track = track;
    v.age = ++age;
    v.bank = bank;
    v.blk = v.loop = start;
    v.end = (uint32_t)bank->d.size();
    uint32_t adsr;
    if (w) {
        v.rate_ratio = (double)w->rate / rate;
        v.root = p->root;
        adsr = (uint32_t)w->adsr1 | (uint32_t)w->adsr2 << 16;
    } else {
        // Built-in waves play at SPU rate (48 kHz) for note 93 + 12/128 semitone; the
        // default envelope is 07FF / DFC3. The noise generator's clock is the note's low 6 bits.
        v.rate_ratio = 48000.0 / rate * std::pow(2.0, -12.0 / 128.0 / 12.0);
        v.root = 93;
        v.noise = fallback == 6;
        v.noise_clock = key & 0x3F;   // (update_pitch: the pitch's key)
        adsr = 0xDFC307FFu;
    }
    v.note = key;
    porta_from(c, key, v.porta_off, v.porta_step);   // portamento: slide from the channel's last key
    v.porta_count = c.porta_time;
    c.last_key = (int8_t)key;
    v.vib_delay = c.vib_delay;
    // Reverb send (the driver's note-on): effects with header byte 3 bit 0 send all their
    // voices, except in mode 10; the others only channels with a CC91 value.
    v.rev = (s.hdr3 & 1) ? rev_drv_mode != 10 : c.rev >= 1;
    // (IWAV bytes 12-15 are 00 7F 7F 00 in some banks and all zero in others: not a volume)
    v.vel = vel;
    adsr = (adsr & c.adsr_keep) | c.adsr_set;
    v.env.start((uint16_t)adsr, (uint16_t)(adsr >> 16));
    if (!v.noise) v.cur = v.next_sample();
    update_pitch(si, ch);
    int active = 0;
    for (auto& x : voices) active += x.on;
    peak_voices = std::max(peak_voices, active);
}

void SoundDriver::note_off(int si, int ch, int key) {
    for (auto& v : voices)
        if (v.on && v.seq == si && v.chan == ch && v.key == key && v.env.phase < 3) v.env.release();
}

// As the driver: with portamento on (and a time, and a last key) a note or 0x400 starts
// (last key - key) semitones away and steps 1/time of that per driver tick.
void SoundDriver::porta_from(const Chan& c, int key, int& off, int& step) {
    off = step = 0;
    if (!c.porta || c.porta_time == 0 || c.last_key == 0) return;
    off = (c.last_key - key) * 128;
    step = off / c.porta_time;
}

void SoundDriver::voice_pitch(Voice& v) {
    const Seq& s = seqs[v.seq];
    const Chan& c = s.ch[v.chan];
    // In 1/128 semitone, as the driver adds it up (clamped to its 0-0x3FFF).
    double p = v.note * 128.0 + (c.bend - 8192) * c.bend_range / 64.0 + c.fine + s.shift * 128.0 + v.porta_off;
    if (c.vib_depth != 0) {   // vibrato: a 16-step triangle (0..127, upward only) times the depth
        int i = v.vib_phase >> 4;
        int tri = i <= 8 ? std::min(127, i * 16) : (16 - i) * 16;
        int d = tri * c.vib_depth;
        p += v.noise ? d : (d < 0 ? d + 63 : d) >> 6;
    }
    p = std::clamp(p, 0.0, 16383.0);
    if (v.noise) { v.noise_clock = ((int)p >> 7) & 0x3F; return; }
    double f = v.rate_ratio * std::pow(2.0, (p / 128.0 - v.root) / 12.0);
    v.step = (uint32_t)std::min(f * 65536.0, 65536.0 * 16);
}

void SoundDriver::update_pitch(int si, int ch) {
    for (auto& v : voices)
        if (v.on && v.seq == si && v.chan == ch) voice_pitch(v);
}

// The driver's 100 Hz tick (it runs off the IOP clock every 10 ms): portamento steps and vibrato.
void SoundDriver::driver_tick() {
    for (auto& v : voices) {
        if (!v.on) continue;
        const Chan& c = seqs[v.seq].ch[v.chan];
        bool changed = false;
        if (v.porta_count != 0) {
            if (v.porta_count-- == 1) v.porta_off = v.porta_step = 0;
            else v.porta_off -= v.porta_step;
            changed = true;
        }
        if (v.vib_delay) v.vib_delay--;
        else v.vib_phase = (uint8_t)(v.vib_phase + c.vib_rate + 1);
        if (changed || c.vib_depth != 0) voice_pitch(v);
    }
}

void SoundDriver::render(float* out, int frames) {
    {
        std::vector<Cmd> cmds;
        { std::lock_guard<std::mutex> l(mtx); cmds.swap(pending); }
        for (auto& c : cmds) apply(c);
    }
    std::memset(out, 0, sizeof(float) * 2 * (size_t)frames);
    wet.assign((size_t)frames * 2, 0.0f);
    for (int done = 0; done < frames;) {
        int n = std::min(64, frames - done);
        // Sequencers: events due by the end of this slice.
        for (int si = 0; si < MAX_SEQS; si++) {
            Seq& s = seqs[si];
            if (!s.on) continue;
            s.tick += s.ticks_per_sample * n;
            bool alive = false;
            for (auto& t : s.tr) {
                int guard = 0;   // (a loop with no delay must not spin forever)
                while (!t.done && t.next <= s.tick && ++guard < 4096) seq_event(si, s, t);
                if (guard >= 4096) t.done = true;
                alive |= !t.done;
            }
            if (!alive) {
                bool sounding = false;
                for (auto& v : voices) sounding |= v.on && v.seq == si;
                if (!sounding) s = Seq{};
            }
        }
        // The driver tick (every 10 ms of output).
        tick_samples += n;
        while (tick_samples >= rate / 100.0) { tick_samples -= rate / 100.0; driver_tick(); }
        // Voices.
        for (auto& v : voices) {
            if (!v.on) continue;
            const Seq& sq = seqs[v.seq];
            const Chan& c = sq.ch[v.chan];
            // As the driver: a 7-bit volume from velocity, CC7, CC11 and the sequence's volume
            // (and the patch's), less the distance; then the trim curve and the pan curve.
            int v7 = (int)((int64_t)v.vel * c.vol * c.expr * (int)(sq.vol * 127.0f + 0.5f) >> 21);
            v7 = v7 * (127 - std::min(127, sq.dist + sq.extra_dist)) / 127;
            int t = sq.trim + sq.hdr_trim + (v.track >= 0 && v.track < (int)sq.tr.size() ? sq.tr[(size_t)v.track].trim : 0);
            t = std::clamp(t < 0 ? t * 2 : t * 4, -128, 255);
            float level = (float)(std::max(0.0, curve(v7, t)) / 16383.0);
            if (sq.range == 0 && !sd_pan.empty()) {   // (no range: the channel's pan law gain, sdlib 18)
                int p6 = std::abs(c.x880 - 64) < std::abs(c.pan - 64) ? c.pan : c.x880;
                level *= (p6 < 0x40 ? sd_pan[p6] : sd_pan[127 - p6]) / 16383.0f;
            }
            level *= duck_level(seqs[v.seq]) / 128.0f;   // (ducking, after the curve as the driver)
            if (!(sq.flags & 8)) level *= fade_level();
            float pl, pr;
            pan_gains(sq.angle * 16 + pan_offset(c.pan, c.x880), pl, pr);
            float l = level * pl, r = level * pr;
            float* o = out + (size_t)done * 2;
            float* w = wet.data() + (size_t)done * 2;
            for (int i = 0; i < n; i++) {
                v.env.step();
                float s;
                if (v.noise) {   // the SPU noise generator (one step per 48 kHz sample)
                    v.noise_timer -= (v.noise_clock & 3) + 4;
                    int parity = ((v.noise_level >> 15) ^ (v.noise_level >> 12) ^ (v.noise_level >> 11) ^ (v.noise_level >> 10) ^ 1) & 1;
                    int period = 0x20000 >> (v.noise_clock >> 2);
                    if (v.noise_timer < 0) { v.noise_level = (uint16_t)(v.noise_level * 2 + parity); v.noise_timer += period; }
                    if (v.noise_timer < 0) v.noise_timer += period;
                    s = (int16_t)v.noise_level * (1.0f / 32768.0f) * (v.env.level * (1.0f / 32767.0f));
                } else {
                    s = (v.prev + (v.cur - v.prev) * (v.frac * (1.0f / 65536.0f))) * (v.env.level * (1.0f / 32767.0f));
                    v.frac += v.step;
                    while (v.frac >= 65536) { v.frac -= 65536; v.prev = v.cur; v.cur = v.next_sample(); }
                }
                o[i * 2] += s * l;
                o[i * 2 + 1] += s * r;
                if (v.rev) { w[i * 2] += s * l; w[i * 2 + 1] += s * r; }
                if (v.finished || v.env.phase == 4) { v.on = false; v.bank.reset(); break; }
            }
        }
        done += n;
    }
    clock_ms += frames * 1000.0 / rate;
    render_streams(out, frames);
    // Reverb: the sends of this buffer through the unit; EVOL ramps every 10 ms (sdlib).
    for (int i = 0; i < frames; i++) {
        if (rev_delta != 0 && (rev_tick += 1.0f) >= rate / 100.0f) {
            rev_tick = 0;
            rev_delta *= 7.0f / 8.0f;
            if (std::fabs(rev_delta) < 1.0f / 32768.0f) rev_delta = 0;
            rev.evol = rev_target - rev_delta;
        }
        if (rev.on) rev.sample(wet[i * 2], wet[i * 2 + 1], out[i * 2], out[i * 2 + 1]);
    }
    {   // the running-effects table the driver reports (status + 0x8C): {ID | key << 13, serial}, 0x1FFF free
        uint32_t t[MAX_SEQS * 2];
        for (int i = 0; i < MAX_SEQS; i++) {
            const Seq& q = seqs[i];
            t[i * 2] = q.on ? ((q.id & 0xFFF) | (q.key & 0xFFF) << 13) : 0x1FFFu;
            t[i * 2 + 1] = q.on ? q.serial : 0;
        }
        std::lock_guard<std::mutex> l(mtx);
        std::memcpy(seq_table, t, sizeof t);
    }
    for (int i = 0; i < frames * 2; i++) {   // soft limit
        float x = out[i];
        out[i] = x / (1.0f + std::fabs(x) * 0.25f);
    }
}

// One 256-sample frame of the song: the next block, every active track decoded and mixed.
void SoundDriver::music_frame() {
    Music& m = music;
    if (m.ring.empty() || mtaf_table.empty()) {   // (not fed in time: silence, as the driver's)
        for (int side = 0; side < 2; side++) m.pcm[side].insert(m.pcm[side].end(), 256, 0);
        return;
    }
    std::vector<uint8_t> b = std::move(m.ring.front());
    m.ring.pop_front();
    double now = m.now_ms();
    m.master.step(now);
    int mix[2][256] = {};
    size_t p = 0;
    for (int i = 0; i < 8 && p + 0x110 <= b.size(); i++) {
        if (!m.active[i]) continue;
        m.track[i].step(now);
        int cat = (int)(u32(&m.hdr[0x74]) >> ((i & 7) * 4) & 15);
        int g = mtaf_gain.empty() ? 127 : mtaf_gain[cat * 16 + m.mode * 2];
        int gain = g ? (g + 1) * 0x80 - 1 : 0;
        int vol = ((m.master.cur * (int8_t)m.hdr[0x104 + i * 0xE0] >> 7) * gain >> 14) * m.track[i].cur >> 14;
        const uint8_t* t = &b[p];
        p += 0x110;
        if (vol == 0) continue;
        for (int side = 0; side < 2; side++) {
            int row = (int16_t)(t[4 + side * 2] | t[5 + side * 2] << 8) << 4;
            int smp = (int16_t)(t[8 + side * 4] | t[9 + side * 4] << 8);
            const uint8_t* codes = t + 0x10 + side * 0x80;
            for (int k = 0; k < 256; k++) {
                int nib = (codes[k >> 1] >> ((k & 1) * 4)) & 15;
                int e = std::clamp(row + nib, 0, 0x1FF) * 2;
                smp += mtaf_table[e];
                row = mtaf_table[e + 1];
                mix[side][k] += smp * vol >> 14;
            }
        }
    }
    for (int side = 0; side < 2; side++)
        for (int k = 0; k < 256; k++) m.pcm[side].push_back((int16_t)std::clamp(mix[side][k], -32768, 32767));
    m.decoded++;
    m.consumed_pos++;
    if (m.consumed_pos >= m.loop_end && m.loop_end > m.loop_start) m.consumed_pos -= m.loop_end - m.loop_start;
}

void SoundDriver::render_streams(float* out, int frames) {
    std::lock_guard<std::mutex> l(smtx);
    // Music.
    Music& m = music;
    if (m.running && (m.state == 4 || m.state == 6)) {
        double step = 48000.0 / rate;
        for (int i = 0; i < frames; i++) {
            for (int side = 0; side < 2; side++) {
                float a = m.prev[side] + (m.cur2[side] - m.prev[side]) * (float)m.frac;
                out[i * 2 + side] += a;
            }
            m.frac += step;
            while (m.frac >= 1.0) {
                m.frac -= 1.0;
                if (m.pcm[0].empty()) {
                    music_frame();
                    m.frames++;
                    if (++m.song_pos >= m.total && m.total > 0) m.song_pos = m.restart;
                }
                for (int side = 0; side < 2; side++) {
                    m.prev[side] = m.cur2[side];
                    m.cur2[side] = m.pcm[side].front() * (1.0f / 32768.0f);
                    m.pcm[side].pop_front();
                }
            }
            if (m.state == 6 && m.master.cur == 0 && m.now_ms() >= m.master.t0 + m.master.dur) {   // faded out
                m.state = 0; m.running = false; m.ring.clear(); m.pcm[0].clear(); m.pcm[1].clear();
                break;
            }
        }
    }
    for (auto& st : streams) {
        if (st.state != 4) continue;
        double step = st.rate / rate;
        float vl, vr;
        if (st.stereo) { vl = vr = 1.0f; }
        else pan_gains(st.pan * 16, vl, vr);
        for (int i = 0; i < frames; i++) {
            if (st.fade_step != 0) {
                st.gain += st.fade_step;
                if ((st.fade_step > 0 && st.gain >= st.target) || (st.fade_step < 0 && st.gain <= st.target)) { st.gain = st.target; st.fade_step = 0; }
            }
            float a = st.prev[0] + (st.cur[0] - st.prev[0]) * (float)st.frac;
            float b = st.stereo ? st.prev[1] + (st.cur[1] - st.prev[1]) * (float)st.frac : a;
            out[i * 2] += a * st.gain * vl;
            out[i * 2 + 1] += b * st.gain * vr;
            st.frac += step;
            while (st.frac >= 1.0) {
                st.frac -= 1.0;
                for (int side = 0; side < (st.stereo ? 2 : 1); side++) {
                    st.prev[side] = st.cur[side];
                    if (st.pcm[side].empty()) st.cur[side] = 0;   // (fed too late: silence, as the SPU would repeat old data)
                    else { st.cur[side] = st.pcm[side].front() * (1.0f / 32768.0f); st.pcm[side].pop_front(); }
                }
                st.pos += 16.0 / 28.0;
                // The voice has played past the last copy: copy the next chunk (one per half).
                while (st.pos > st.refilled && !st.ring.empty()) {
                    const auto& c = st.ring.front();
                    st.decode(c.data(), 0);
                    if (st.stereo) st.decode(c.data() + 0x800, 1);
                    st.ring.pop_front();
                    st.refilled += 0x800;
                    st.allowed++;
                }
            }
            if (st.pos >= st.size) {   // the end: the driver keys the voices off and goes idle
                st.state = 1;
                st.ring.clear();
                st.pcm[0].clear(); st.pcm[1].clear();
                break;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Output

namespace {
const GUID CLSID_MMDevEnum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const GUID IID_MMDevEnum = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const GUID IID_AudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const GUID IID_AudioRender = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
const GUID SUBTYPE_FLOAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
}  // namespace

void SoundDriver::audio_thread() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* ac = nullptr;
    IAudioRenderClient* rc = nullptr;
    WAVEFORMATEX* fmt = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto fail = [&](const char* what, HRESULT hr) {
        std::printf("[sound] %s failed (0x%08lX): no sound\n", what, (unsigned long)hr);
    };
    HRESULT hr = CoCreateInstance(CLSID_MMDevEnum, nullptr, CLSCTX_ALL, IID_MMDevEnum, (void**)&en);
    if (FAILED(hr)) fail("audio device enumeration", hr);
    else if (FAILED(hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) fail("default audio device", hr);
    else if (FAILED(hr = dev->Activate(IID_AudioClient, CLSCTX_ALL, nullptr, (void**)&ac))) fail("audio client", hr);
    else if (FAILED(hr = ac->GetMixFormat(&fmt))) fail("mix format", hr);
    else if (FAILED(hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 400000, 0, fmt, nullptr))) fail("audio stream", hr);
    else if (FAILED(hr = ac->SetEventHandle(ev))) fail("audio event", hr);
    else if (FAILED(hr = ac->GetService(IID_AudioRender, (void**)&rc))) fail("render client", hr);
    if (rc) {
        bool is_float = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                        (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((WAVEFORMATEXTENSIBLE*)fmt)->SubFormat == SUBTYPE_FLOAT);
        bool is_s16 = !is_float && fmt->wBitsPerSample == 16;
        int chans = fmt->nChannels;
        UINT32 frames_total = 0;
        ac->GetBufferSize(&frames_total);
        if (!is_float && !is_s16) {
            std::printf("[sound] device format not supported (%u bits): no sound\n", fmt->wBitsPerSample);
        } else {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            ac->Start();
            std::vector<float> mix;
            while (!stop.load()) {
                WaitForSingleObject(ev, 100);
                UINT32 pad = 0;
                if (FAILED(ac->GetCurrentPadding(&pad))) break;
                UINT32 n = frames_total - pad;
                if (!n) continue;
                BYTE* buf = nullptr;
                if (FAILED(rc->GetBuffer(n, &buf))) break;
                mix.resize((size_t)n * 2);
                render(mix.data(), (int)n);
                for (UINT32 i = 0; i < n; i++) {
                    for (int k = 0; k < chans; k++) {
                        float s = k < 2 ? mix[i * 2 + k] : 0.0f;
                        if (is_float) ((float*)buf)[i * chans + k] = s;
                        else ((int16_t*)buf)[i * chans + k] = (int16_t)std::clamp((int)(s * 32767.0f), -32768, 32767);
                    }
                }
                rc->ReleaseBuffer(n, 0);
            }
            ac->Stop();
        }
    }
    if (fmt) CoTaskMemFree(fmt);
    if (rc) rc->Release();
    if (ac) ac->Release();
    if (dev) dev->Release();
    if (en) en->Release();
    CloseHandle(ev);
    CoUninitialize();
}

void SoundDriver::load_builtins(Iso& iso) {
    // MODNCD.IPK: per module a 16-byte header {size, string offset, string length, 0} and the
    // module, XOR-ed word by word with a key starting at 0x7E8A6B4C (+0xA84E6B2E per word,
    // restarting per module; as PLD.IRX). In sddrv_mn.irx the 0x80 bytes it uploads to SPU
    // RAM 0x5020 sit at 0x28188 in its loaded image (this disc's driver; checked below:
    // the six waves are one-block loops, flags 07).
    builtin_tried = true;
    IsoEntry e;
    if (!iso.find("MODULES/MODNCD.IPK", e)) return;
    std::vector<uint8_t> pk(e.size);
    if (iso.read(e, 0, pk.data(), pk.size()) != pk.size()) return;
    size_t pos = 0;
    while (pos + 16 <= pk.size()) {
        uint32_t key = 0x7E8A6B4Cu;
        auto dec = [&](size_t n) {
            std::vector<uint8_t> out(n);
            for (size_t k = 0; k + 4 <= n; k += 4) {
                uint32_t wd = u32(&pk[pos + k]) ^ key;
                key += 0xA84E6B2Eu;
                std::memcpy(&out[k], &wd, 4);
            }
            pos += n;
            return out;
        };
        std::vector<uint8_t> h = dec(16);
        uint32_t size = u32(&h[0]), soff = u32(&h[4]);
        if (size == 0 || size > pk.size() - pos) return;
        std::vector<uint8_t> m = dec(size);
        if (soff >= m.size()) continue;
        std::string name((const char*)&m[soff], strnlen((const char*)&m[soff], m.size() - soff));
        if (name.find("libsd") != std::string::npos && m.size() >= 0x60 && rev_presets.empty()) {
            // libsd's reverb presets: per mode {u32, 32 registers} from image 0x4DE0, the
            // work-area sizes (u32, 8-byte units) at 0x4DB8 (checked: room = 007D 005B ...).
            uint32_t ph = u32(&m[0x1C]);
            if (ph + 64 <= m.size()) {
                uint32_t sg = u32(&m[ph + 32 + 4]);
                if ((size_t)sg + 0x4DE0 + 10 * 0x44 <= m.size() && m[sg + 0x4DE0 + 0x44 + 4] == 0x7D && m[sg + 0x4DE0 + 0x44 + 6] == 0x5B) {
                    rev_presets.resize(10 * 32);
                    for (int md = 0; md < 10; md++) std::memcpy(&rev_presets[md * 32], &m[sg + 0x4DE0 + md * 0x44 + 4], 64);
                    rev_sizes.resize(10);
                    for (int md = 0; md < 10; md++) rev_sizes[md] = u32(&m[sg + 0x4DB8 + md * 4]);
                }
            }
            continue;
        }
        if (name.find("sdlib") != std::string::npos && m.size() >= 0x60 && sd_pan.empty()) {
            // sdlib's volume curves (export 17: 2 x 128 int16 at image 0x35A8 / 0x36A8) and pan
            // law (export 18: 128 int16 at 0x37A8). Checked: pan[0] = 16383, pan[127] = 0.
            uint32_t ph = u32(&m[0x1C]);
            if (ph + 64 <= m.size()) {
                uint32_t sg = u32(&m[ph + 32 + 4]);
                if ((size_t)sg + 0x37A8 + 256 <= m.size()) {
                    auto tab = [&](uint32_t at) { std::vector<int16_t> t(128); std::memcpy(t.data(), &m[sg + at], 256); return t; };
                    std::vector<int16_t> p = tab(0x37A8);
                    if (p[0] == 16383 && p[127] == 0) { sd_pan = p; sd_curve_a = tab(0x35A8); sd_curve_b = tab(0x36A8); }
                }
            }
            continue;
        }
        if (name.find("sddrv_mn") == std::string::npos || m.size() < 0x60) continue;
        uint32_t phoff = u32(&m[0x1C]);
        if (phoff + 64 > m.size()) return;
        uint32_t seg = u32(&m[phoff + 32 + 4]);
        if ((size_t)seg + 0x28188 + 0x80 > m.size()) return;
        auto b = std::make_shared<Bank>();
        b->d.assign(m.begin() + seg + 0x28188, m.begin() + seg + 0x28188 + 0x80);
        for (int k = 0; k < 6; k++) if (b->d[k * 16 + 1] != 0x07) return;   // (not this driver version)
        builtin = b;
        // The music decoder's tables: 0x800 bytes at 0x12560 (checked: row 0 starts 1/0, 5/0)
        // and the track gains, 0x100 bytes at 0x12460 (mode 0: 127 for every category).
        if ((size_t)seg + 0x12D60 <= m.size()) {
            // The ducking table: 8 modes x 8 categories at 0x137E8 (checked: mode 0 all 127).
            bool flat = true;
            for (int k = 0; k < 8; k++) flat = flat && m[seg + 0x137E8 + k] == 127;
            if (flat) duck_table.assign(m.begin() + seg + 0x137E8, m.begin() + seg + 0x137E8 + 64);
            // The surround pan table (0x28280; checked: entry 0 is {11584, 11584}, -3 dB each).
            // (513 entries read: the mirror of a sound straight behind indexes one past the end.)
            if ((size_t)seg + 0x28280 + 2052 <= m.size() && u32(&m[seg + 0x28280]) == 0x2D402D40u) {
                surround_pan.resize(1026);
                std::memcpy(surround_pan.data(), &m[seg + 0x28280], 2052);
            }
            // The CC10 -> angle table the pan uses (0x28A44; read as the driver indexes it).
            if ((size_t)seg + 0x28A44 + 0x1100 <= m.size()) pan_map.assign(m.begin() + seg + 0x28A44, m.begin() + seg + 0x28A44 + 0x1100);
            // The per-key pitch offsets: 16 x int16 at 0x28240 (checked: entry 0 = 0, 1 = -64).
            if ((size_t)seg + 0x28260 <= m.size() && u32(&m[seg + 0x28240]) == 0xFFC00000u) {
                key_pitch.resize(16);
                std::memcpy(key_pitch.data(), &m[seg + 0x28240], 32);
            }
            const uint8_t* t = &m[seg + 0x12560];
            if (u32(t) == 0x00000001u && u32(t + 4) == 0x00000005u) {
                mtaf_table.resize(0x400);
                std::memcpy(mtaf_table.data(), t, 0x800);
                mtaf_gain.assign(m.begin() + seg + 0x12460, m.begin() + seg + 0x12560);
            }
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// API

SoundDriver* snd_create(bool live, const std::string& wav_path, std::string& info) {
    auto* s = new SoundDriver();
    if (!wav_path.empty()) {
        s->wav = std::fopen(wav_path.c_str(), "wb");
        if (!s->wav) { info = "cannot write " + wav_path; delete s; return nullptr; }
        uint8_t hdr[44] = {};
        std::fwrite(hdr, 1, 44, s->wav);   // (filled in by snd_free)
        info = "rendering to " + wav_path;
        return s;
    }
    if (live) {
        // The device's mix rate (usually 48 kHz) is only known on the audio thread; ask here.
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        IAudioClient* ac = nullptr;
        WAVEFORMATEX* fmt = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_MMDevEnum, nullptr, CLSCTX_ALL, IID_MMDevEnum, (void**)&en)) &&
            SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
            SUCCEEDED(dev->Activate(IID_AudioClient, CLSCTX_ALL, nullptr, (void**)&ac)) && SUCCEEDED(ac->GetMixFormat(&fmt))) {
            s->rate = fmt->nSamplesPerSec;
            char b[96];
            std::snprintf(b, sizeof b, "WASAPI %u Hz, %u channels", (unsigned)fmt->nSamplesPerSec, (unsigned)fmt->nChannels);
            info = b;
        } else {
            info = "no audio device";
        }
        if (fmt) CoTaskMemFree(fmt);
        if (ac) ac->Release();
        if (dev) dev->Release();
        if (en) en->Release();
        s->live = true;
        s->th = std::thread([s] { s->audio_thread(); });
    }
    return s;
}

void snd_free(SoundDriver* s) {
    if (!s) return;
    s->stop = true;
    if (s->th.joinable()) s->th.join();
    if (s->wav) {
        uint32_t data = (uint32_t)(s->wav_frames * 4), rate = (uint32_t)s->rate;
        uint8_t h[44];
        std::memcpy(h, "RIFF", 4);
        uint32_t riff = 36 + data; std::memcpy(h + 4, &riff, 4);
        std::memcpy(h + 8, "WAVEfmt ", 8);
        uint32_t fl = 16; std::memcpy(h + 16, &fl, 4);
        uint16_t pcm = 1, ch = 2, ba = 4, bits = 16;
        std::memcpy(h + 20, &pcm, 2); std::memcpy(h + 22, &ch, 2); std::memcpy(h + 24, &rate, 4);
        uint32_t br = rate * 4; std::memcpy(h + 28, &br, 4);
        std::memcpy(h + 32, &ba, 2); std::memcpy(h + 34, &bits, 2);
        std::memcpy(h + 36, "data", 4); std::memcpy(h + 40, &data, 4);
        std::fseek(s->wav, 0, SEEK_SET);
        std::fwrite(h, 1, 44, s->wav);
        std::fclose(s->wav);
    }
    delete s;
}

bool snd_load_bank(SoundDriver* s, Iso& iso, uint32_t lba, uint32_t slot) {
    if (!s || !iso.is_open()) return false;
    if (!s->builtin_tried) s->load_builtins(iso);   // (read before the audio thread uses it: published with the first bank)
    // A stage's sound section is at most ~1.2 MB; read enough for the whole chain.
    std::vector<uint8_t> raw;
    if (!iso.read_lsn(lba, 720, raw) && !iso.read_lsn(lba, 64, raw)) return false;
    std::vector<std::shared_ptr<Bank>> banks;
    size_t at = 0;
    while (true) {
        size_t next = 0;
        auto b = parse_bank(raw, at, next);
        if (!b) break;
        b->lba = lba;
        b->slot = slot;
        banks.push_back(b);
        at = next;
        while (at + 4 <= raw.size() && at < next + 64 && std::memcmp(&raw[at], "IPSQ", 4) != 0) at += 4;
    }
    if (banks.empty()) return false;
    s->banks_loaded++;
    std::lock_guard<std::mutex> l(s->mtx);
    // (the same section loaded again moves to the end: the log stays short)
    s->load_log.erase(std::remove_if(s->load_log.begin(), s->load_log.end(), [&](auto& e) { return e.first == lba; }), s->load_log.end());
    s->load_log.push_back({lba, slot});
    Cmd c;
    c.kind = 0;
    c.banks = std::move(banks);
    s->pending.push_back(std::move(c));
    return true;
}

uint32_t snd_find_stage_bank(Iso& iso, const std::string& stage) {
    // STAGE_N.DAT's table of contents (as tools/dat_toc.py): sector 0 = u32 K, then 12
    // header bytes and 0x14-byte entries {name[16], u32 sector}, XOR-ed with a keystream
    // s = K, c = K ^ 0xF0F0, per word w ^= s, s = s * 0x02E90EDD + c. A stage's sound
    // section is the sector inside it that starts with an IPSQ bank.
    IsoEntry e;
    if (!iso.find("MGS/NET/STAGE_N.DAT", e)) return 0;
    std::vector<uint8_t> toc;
    if (!iso.read_lsn(e.lba, 2, toc) || toc.size() < 0x40) return 0;
    uint32_t k = u32(&toc[0]), s = k, c = k ^ 0xF0F0;
    for (size_t o = 4; o + 4 <= toc.size(); o += 4) {
        uint32_t w = u32(&toc[o]) ^ s;
        std::memcpy(&toc[o], &w, 4);
        s = s * 0x02E90EDDu + c;
    }
    uint32_t count = u32(&toc[8]) & 0xFFFF;
    for (uint32_t i = 0; i < count && 0x10 + (i + 1) * 0x14 <= toc.size(); i++) {
        const uint8_t* ent = &toc[0x10 + i * 0x14];
        if (std::strncmp((const char*)ent, stage.c_str(), 16) != 0) continue;
        uint32_t first = u32(ent + 16);
        uint32_t last = i + 1 < count ? u32(ent + 16 + 0x14) : first + 4096;
        std::vector<uint8_t> sec;
        for (uint32_t sc = first; sc < last; sc++)
            if (iso.read_lsn(e.lba + sc, 1, sec) && sec.size() >= 4 && std::memcmp(sec.data(), "IPSQ", 4) == 0) return e.lba + sc;
        return 0;
    }
    return 0;
}

void snd_command(SoundDriver* s, uint32_t cmd, uint32_t a, uint32_t b, uint32_t c) {
    if (!s) return;
    (void)b;
    uint32_t op = cmd >> 24;
    Cmd x;
    switch (op) {
        case 0x43: x.kind = 1; break;   // play
        case 0x44: x.kind = 3; break;   // stop
        case 0x46: x.kind = 4; break;   // pitch
        case 0x53:                      // stop effects by group mask (a & 0x7F; 0 = all)
            if ((a & 0x7F) != 0) return;   // (per-group: the group of an effect isn't known yet)
            x.kind = 6;
            break;
        case 0x06: x.kind = 7; break;   // reverb mode / depth (the driver's 0x51; in cmd bits 0-13)
        case 0x07:                      // music gain mode (forwarded as 0xA1)
            snd_music_command(s, 0xA1000000u | (cmd & 0x7F), 0, 0, {});
            return;
        case 0x40: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E:
        case 0x51: case 0x52:
            return;                     // (driver settings / loads / queries)
        case 0x54: x.kind = 10; break;  // global effects fade
        case 0x04:                      // ducking mode (0x0C-0x12), surround on / off (4 / 5), reverb lock (6 / 7); (the others: pause modes, not yet)
            if ((cmd & 0xFFFFFF) >= 4 && (cmd & 0xFFFFFF) <= 7) { x.kind = 8; break; }
            if ((cmd & 0xFFFFFF) < 0x0C || (cmd & 0xFFFFFF) > 0x12) return;
            x.kind = 8;
            break;
        case 0x08:                      // (the camera's yaw, for effects panned relative to it: none on this disc)
            return;
        case 0x09:                      // (the driver's 0x53 with mask 0: stop every effect)
            if ((cmd & 0x7F) != 0) return;
            x.kind = 6;
            break;
        default: x.kind = 5; break;     // parameter update of running effects
    }
    x.id = cmd & 0xFFF;
    x.key = (cmd >> 12) & 0xFFF;
    x.a = x.kind == 7 ? (cmd & 0x3FFF) : x.kind == 8 ? (cmd & 0xFFFFFF) : a;
    x.c = c;
    std::lock_guard<std::mutex> l(s->mtx);
    s->pending.push_back(std::move(x));
}

void snd_stop_all(SoundDriver* s) {
    if (!s) return;
    {   // (streams too: a state without their block resumes with them idle)
        std::lock_guard<std::mutex> ls(s->smtx);
        s->music = Music{};
        for (auto& st : s->streams) st = Stream{};
    }
    std::lock_guard<std::mutex> l(s->mtx);
    s->load_log.clear();
    Cmd x;
    x.kind = 2;
    s->pending.push_back(std::move(x));
    // The reverb as the game sets it at first (06000A0A: mode 10, depth 20; indoor maps switch
    // to mode 4) and its lock (04000006 at boot); a newer savestate's stream block then
    // restores the saved modes.
    Cmd r;
    r.kind = 7;
    r.a = 0x0A0A;
    s->pending.push_back(std::move(r));
    Cmd k;
    k.kind = 8;
    k.a = 6;
    s->pending.push_back(std::move(k));
}

void snd_stream_command(SoundDriver* s, uint32_t cmd, uint32_t a, uint32_t b, const std::vector<uint8_t>& data) {
    if (!s) return;
    int ch = cmd & 1;
    std::lock_guard<std::mutex> l(s->smtx);
    Stream& st = s->streams[ch];
    auto stop = [&] {
        st.state = 1; st.play_req = false;
        st.ring.clear(); st.pcm[0].clear(); st.pcm[1].clear();
    };
    switch (cmd >> 24) {
        case 0xCD: {   // start: data = the 0x40-byte header ("VAG1" mono / "VAG2" stereo)
            if (st.state >= 2) stop();   // (the driver stops a busy channel first)
            if (data.size() < 0x14 || std::memcmp(data.data(), "VAG", 3) != 0) break;
            st = Stream{};
            st.stereo = data[3] == '2';
            st.size = (uint32_t)data[12] << 24 | data[13] << 16 | data[14] << 8 | data[15];
            st.rate = (uint32_t)data[17] << 16 | data[18] << 8 | data[19];
            if (st.rate == 0) st.rate = 48000;
            st.allowed = 15;
            st.refilled = 0x800;
            st.state = 2;
            break;
        }
        case 0xD2: {   // feed: b chunks
            size_t chunk = st.stereo ? 0x1000 : 0x800;
            for (uint32_t i = 0; i < b && (i + 1) * chunk <= data.size(); i++)
                st.ring.emplace_back(data.begin() + i * chunk, data.begin() + (i + 1) * chunk);
            st.fed += b;
            st.received += b * 0x800;
            break;
        }
        case 0xC3: st.play_req = true; break;
        case 0xC4: if (st.state >= 3) stop(); break;
        case 0xC5: {   // pause / resume (a: 0 toggle, 1 pause, 2 resume)
            uint32_t m = a & 0x7F;
            if (st.state == 4 && m != 2) st.state = 5;
            else if (st.state == 5 && m != 1) st.state = 4;
            break;
        }
        case 0xD9: {   // volume: bits 21-27 fade time, 14-20 pan, 7-13 volume, 0-6 trim
            int fade = (a >> 21) & 0x7F;
            st.pan = (a >> 14) & 0x7F;
            st.vol = (a >> 7) & 0x7F;
            st.trim = a & 0x7F;
            st.target = (float)(std::max(0.0, s->curve(st.vol, st.trim)) / 16383.0);
            double samples = fade ? fade * 20 * s->rate / 100.0 : 0;   // (x20 driver ticks)
            if (samples < 1) { st.gain = st.target; st.fade_step = 0; }
            else st.fade_step = (float)((st.target - st.gain) / samples);
            break;
        }
        default: break;   // (0xCC 3 and 0xD6 with 0, the only ones the game sends, change nothing here: stream reverb
                          //  needs 0xCC 6, never sent; 0xD7 / 0xD8 partial volumes: not sent)
    }
}

void snd_stream_status(SoundDriver* s, int ch, uint32_t w[6]) {
    std::lock_guard<std::mutex> l(s->smtx);
    Stream& st = s->streams[ch & 1];
    // Advance the start-up states here (once per VBlank, as the driver does within a tick or two).
    if (st.state == 2) { st.size += 0x1000; st.state = 3; }
    if (st.state == 3 && st.play_req && st.fed > 0) {
        st.state = 4;
        st.pcm[0].assign(0x1000 / 16 * 28, 0);   // the silent SPU buffer
        if (st.stereo) st.pcm[1].assign(0x1000 / 16 * 28, 0);
    }
    uint32_t chunk = st.stereo ? 0x1000 : 0x800;
    uint32_t pitch = ((((st.rate << 12) / 48000) - 0xFF) & 0xFFF) + 0xFF;
    uint32_t played = (uint32_t)std::max(0.0, st.pos - 0x1000) << (st.stereo ? 1 : 0);
    w[0] = (uint32_t)st.state;
    w[1] = (pitch & 0x3FFF) | chunk << 19;
    w[2] = (st.stereo ? 1u : 0u) | (played & 0x0FFFFFFF) << 1;
    w[3] = st.received << (st.stereo ? 1 : 0);
    w[4] = std::min(st.allowed, (st.size + 0x7FF) >> 11);
    w[5] = st.fed;
}

void snd_music_command(SoundDriver* s, uint32_t cmd, uint32_t a, uint32_t b, const std::vector<uint8_t>& data) {
    if (!s) return;
    std::lock_guard<std::mutex> l(s->smtx);
    Music& m = s->music;
    uint32_t op = cmd >> 24;
    switch (op) {
        case 0x92: {   // start: data = the 0x800-byte header (a = 0: none)
            int preset = m.preset_next, mode = m.mode;
            m = Music{};
            m.mode = mode;
            if (a == 0 || data.size() < 0x800 || std::memcmp(data.data(), "MTAF", 4) != 0) { m.state = a ? -1 : 0; break; }
            m.hdr = data;
            m.blk = u32(&m.hdr[0x60]);
            if (m.blk < 0x110 || m.blk > 0x7000) { m.state = -1; break; }
            m.cap = 0x7000 / m.blk;
            m.loop_start = (int)u32(&m.hdr[0x58]) >> 8;
            m.loop_end = (int)u32(&m.hdr[0x5C]) >> 8;
            m.total = (int)u32(&m.hdr[0x68]);
            m.restart = (int)u32(&m.hdr[0x64]);
            m.consumed_pos = (int)m.cap - 1;
            m.master.cur = m.master.to = 0x3FFF;
            for (int i = 0; i < 8; i++) {
                uint32_t type = u32(&m.hdr[0x100 + i * 0xE0]);
                m.active[i] = type == 0;   // (the only codec this disc's songs use; 0x100 decodes the same)
                m.track[i].cur = m.track[i].to = Music::level((int8_t)m.hdr[0x105 + i * 0xE0]);
            }
            m.preset_next = preset;
            if ((u32(&m.hdr[0x70]) >> 2 & 1) && preset >= 0) { m.preset(preset); m.preset_next = -1; }
            m.state = 3;
            break;
        }
        case 0x97: {   // feed: b blocks (the same buffer twice is ignored, as the driver does)
            if (m.state < 3 || data.size() < 4) break;
            uint32_t id = u32(data.data()) >> 8;
            if (id == m.last_id) break;
            m.last_id = id;
            for (uint32_t i = 0; i < b && (i + 1) * m.blk <= data.size(); i++)
                m.ring.emplace_back(data.begin() + i * m.blk, data.begin() + (i + 1) * m.blk);
            m.fed += b;
            m.fed_pos += (int)b;
            if (m.fed_pos >= m.loop_end && m.loop_end > m.loop_start) m.fed_pos -= m.loop_end - m.loop_start;
            break;
        }
        case 0x83:     // play: a preset queued by 0xA6 starts now (fading in)
            if (m.state >= 3) {
                m.running = true;
                if (m.preset_next >= 0) { m.preset(m.preset_next); m.preset_next = -1; }
            }
            break;
        case 0x84: {   // stop, fading out over bits 7-13 x 100 ms (at least 300)
            if (!m.running) { m.state = 0; m.ring.clear(); break; }
            int t = std::max(3, (int)((a >> 7) & 0x7F));
            m.master.set(0, m.now_ms(), t * 100.0 + 1);
            m.state = 6;
            break;
        }
        case 0x88: {   // master volume: bits 0-6, fade bits 7-13 x 100 ms
            int v = a & 0x7F, t = (a >> 7) & 0x7F;
            if (!m.running) m.master.cur = m.master.to = Music::level(v);
            else m.master.set(Music::level(v), m.now_ms(), t * 100.0 + 1);
            break;
        }
        case 0x87: {   // track volume (bits 7-13), at once
            int i = cmd & 7;
            m.track[i].to = m.track[i].cur = Music::level((a >> 7) & 0x7F);
            break;
        }
        case 0xA3: {   // track volume (bits 7-13) with a fade (bits 14-20 x 100 ms)
            int i = cmd & 7;
            m.track[i].set(Music::level((a >> 7) & 0x7F), m.now_ms(), ((a >> 14) & 0x7F) * 100.0 + 1);
            break;
        }
        case 0x89: m.preset((int)(cmd & 0x7F)); break;     // volume preset
        case 0xA6: m.preset_next = (int)(cmd & 0x3F); break;   // preset for the next start
        case 0xA1: {   // mode (the highest set bit of 0-6 + 1; 0 = none): picks the gain column
            int md = 0;
            for (int k = 0; k <= 6; k++) if (cmd & (1u << k)) md = k + 1;   // (the highest set bit wins)
            m.mode = md;
            break;
        }
        case 0x91:     // pause (2) / resume (3)
            if ((cmd & 0xFFFFFF) == 2 && m.state == 4) m.state = 5;
            else if ((cmd & 0xFFFFFF) == 3 && m.state == 5) m.state = 4;
            break;
        default: break;
    }
}

void snd_music_status(SoundDriver* s, uint32_t w[11]) {
    std::lock_guard<std::mutex> l(s->smtx);
    Music& m = s->music;
    if (m.state == 3) m.state = 4;   // (the driver's next tick)
    uint32_t allowed = m.cap ? m.fed + (m.cap - (uint32_t)std::min<size_t>(m.ring.size(), m.cap)) - 1 : 0;
    w[0] = (uint32_t)(m.state & 0xFF);
    w[1] = allowed;
    w[2] = m.fed;
    w[3] = (uint32_t)m.consumed_pos;
    w[4] = (uint32_t)m.fed_pos;
    w[5] = m.frames;
    w[6] = (uint32_t)m.song_pos;
    w[7] = 0;
    w[8] = m.blk;
    w[9] = m.blk ? (uint32_t)m.loop_start : 0;
    w[10] = m.blk ? (uint32_t)m.loop_end : 0;
}

void snd_effect_status(SoundDriver* s, uint32_t w[88]) {
    std::lock_guard<std::mutex> l(s->mtx);
    std::memcpy(w, s->seq_table, sizeof s->seq_table);
}

uint32_t snd_music_block(SoundDriver* s) {
    std::lock_guard<std::mutex> l(s->smtx);
    return s->music.blk;
}

// Stream state for savestates: the music player and both VAG channels, as they are (the EE's
// stream objects in the saved memory expect the driver's counters to carry on).
namespace {
struct Out {
    std::vector<uint8_t>& v;
    template <class T> void pod(const T& x) { const uint8_t* p = (const uint8_t*)&x; v.insert(v.end(), p, p + sizeof x); }
    void bytes(const std::vector<uint8_t>& b) { pod((uint32_t)b.size()); v.insert(v.end(), b.begin(), b.end()); }
    void pcm(const std::deque<int16_t>& q) { pod((uint32_t)q.size()); for (int16_t x : q) pod(x); }
    void ring(const std::deque<std::vector<uint8_t>>& r) { pod((uint32_t)r.size()); for (auto& b : r) bytes(b); }
};
struct In {
    const uint8_t* p; size_t n; bool ok = true;
    template <class T> void pod(T& x) { if (n < sizeof x) { ok = false; std::memset((void*)&x, 0, sizeof x); return; } std::memcpy(&x, p, sizeof x); p += sizeof x; n -= sizeof x; }
    void bytes(std::vector<uint8_t>& b) {
        uint32_t k = 0; pod(k);
        if (!ok || k > n) { ok = false; return; }
        b.assign(p, p + k); p += k; n -= k;
    }
    void pcm(std::deque<int16_t>& q) {
        uint32_t k = 0; pod(k);
        if (!ok || (size_t)k * 2 > n) { ok = false; return; }
        q.clear(); for (uint32_t i = 0; i < k; i++) { int16_t x; pod(x); q.push_back(x); }
    }
    void ring(std::deque<std::vector<uint8_t>>& r) {
        uint32_t k = 0; pod(k);
        if (!ok || k > 4096) { ok = false; return; }
        r.clear(); for (uint32_t i = 0; i < k && ok; i++) { std::vector<uint8_t> b; bytes(b); r.push_back(std::move(b)); }
    }
};
template <class IO, class M> void music_io(IO& io, M& m) {
    io.pod(m.state); io.pod(m.running); io.bytes(m.hdr); io.pod(m.blk); io.pod(m.cap);
    io.pod(m.loop_start); io.pod(m.loop_end); io.pod(m.total); io.pod(m.restart);
    io.ring(m.ring); io.pod(m.fed); io.pod(m.last_id); io.pod(m.consumed_pos); io.pod(m.fed_pos);
    io.pod(m.frames); io.pod(m.decoded); io.pod(m.song_pos); io.pod(m.preset_next); io.pod(m.mode);
    io.pod(m.master);
    for (auto& t : m.track) io.pod(t);
    for (auto& a : m.active) io.pod(a);
    io.pcm(m.pcm[0]); io.pcm(m.pcm[1]); io.pod(m.frac); io.pod(m.prev); io.pod(m.cur2);
}
template <class IO, class S> void stream_io(IO& io, S& st) {
    io.pod(st.state); io.pod(st.stereo); io.pod(st.play_req); io.pod(st.rate); io.pod(st.size);
    io.pod(st.allowed); io.pod(st.fed); io.pod(st.received); io.pod(st.refilled); io.pod(st.pos);
    io.ring(st.ring); io.pcm(st.pcm[0]); io.pcm(st.pcm[1]); io.pod(st.h1); io.pod(st.h2);
    io.pod(st.frac); io.pod(st.prev); io.pod(st.cur);
    io.pod(st.vol); io.pod(st.trim); io.pod(st.pan); io.pod(st.gain); io.pod(st.target); io.pod(st.fade_step);
}
}  // namespace

std::vector<uint8_t> snd_save_streams(SoundDriver* s) {
    std::vector<uint8_t> v;
    if (!s) return v;
    std::lock_guard<std::mutex> l(s->smtx);
    Out o{v};
    o.pod((uint32_t)3);   // (layout version)
    music_io(o, s->music);
    for (auto& st : s->streams) stream_io(o, st);
    // (2) reverb and ducking modes: the driver's mode, sdlib's, the depth, the ducking and pan modes
    o.pod((int32_t)s->rev_drv_mode); o.pod((int32_t)s->rev_sdlib_mode);
    o.pod((int32_t)std::lround(s->rev_target * 128.0f));
    o.pod((int32_t)(s->duck_mode | (s->pan_surround ? 8 : 0) | (s->pan_signed ? 16 : 0)));   // (+ the pan mode)
    return v;
}

bool snd_load_streams(SoundDriver* s, const std::vector<uint8_t>& v) {
    if (!s || v.empty()) return false;
    Music m;
    Stream st[2];
    In in{v.data(), v.size()};
    uint32_t ver = 0;
    in.pod(ver);
    if (ver < 1 || ver > 3) return false;
    music_io(in, m);
    for (auto& x : st) stream_io(in, x);
    int32_t rdrv = 0, rsd = -1, rdepth = 0, duck = 0;
    if (ver >= 2) { in.pod(rdrv); in.pod(rsd); in.pod(rdepth); in.pod(duck); }
    if (!in.ok) return false;
    if (ver >= 2) {   // (applied on the audio thread, like the commands)
        Cmd c;
        c.kind = 9;
        c.a = (uint32_t)(rdrv & 0xFF) | (uint32_t)(rsd & 0xFF) << 8 | (uint32_t)(rdepth & 0xFF) << 16 | (uint32_t)(duck & 0x1F) << 24 | (ver >= 3 ? 1u << 29 : 0u);
        std::lock_guard<std::mutex> lm(s->mtx);
        s->pending.push_back(std::move(c));
    }
    std::lock_guard<std::mutex> l(s->smtx);
    s->music = std::move(m);
    for (int i = 0; i < 2; i++) s->streams[i] = std::move(st[i]);
    return true;
}

bool snd_stream_stereo(SoundDriver* s, int ch) {
    std::lock_guard<std::mutex> l(s->smtx);
    return s->streams[ch & 1].stereo;
}

void snd_vblank(SoundDriver* s) {
    if (!s || !s->wav) return;
    int frames = (int)(s->rate / 60.0);
    s->scratch.resize((size_t)frames * 2);
    s->render(s->scratch.data(), frames);
    std::vector<int16_t> pcm((size_t)frames * 2);
    for (size_t i = 0; i < pcm.size(); i++) pcm[i] = (int16_t)std::clamp((int)(s->scratch[i] * 32767.0f), -32768, 32767);
    std::fwrite(pcm.data(), 2, pcm.size(), s->wav);
    s->wav_frames += (uint64_t)frames;
}

std::vector<std::pair<uint32_t, uint32_t>> snd_banks(const SoundDriver* s) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    if (!s) return out;
    auto* m = const_cast<SoundDriver*>(s);
    std::lock_guard<std::mutex> l(m->mtx);
    out = s->load_log;
    return out;
}

std::string snd_report(const SoundDriver* s) {
    if (!s) return "";
    char b[256];
    std::snprintf(b, sizeof b, "sound: %llu bank loads, %llu effects played, %llu not found in the loaded banks, %llu notes without an instrument, %llu without a voice, peak %d voices",
                  (unsigned long long)s->banks_loaded, (unsigned long long)s->se_played.load(),
                  (unsigned long long)s->se_missing.load(), (unsigned long long)s->inst_missing,
                  (unsigned long long)s->notes_dropped, s->peak_voices);
    std::string r = b;
    r += s->rev_presets.empty() ? "; reverb presets not found" : "; reverb mode " + std::to_string(s->rev_sdlib_mode) + (s->rev.on ? " on" : " off");
    if (!s->live && !s->missing_ids.empty()) {
        r += "; missing IDs:";
        int n = 0;
        for (auto& [id, cnt] : s->missing_ids) {
            if (++n > 12) break;
            std::snprintf(b, sizeof b, " 0x%03X(%llu)", id, (unsigned long long)cnt);
            r += b;
        }
    }
    return r;
}
