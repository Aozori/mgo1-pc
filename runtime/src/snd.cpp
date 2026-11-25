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
// Not yet: the other Konami functions (sequence volume / pan offsets 0x380-0x382,
// 0x802, 0x880), the stream latency of waves kept in IOP memory (BVAG), SysEx, reverb,
// music streams and ambience.
#include "snd.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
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

constexpr int MAX_VOICES = 48;   // (the SPU2's two cores)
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
    int vel = 0, patch_vol = 127;          // (volume: see voice_levels)
    bool noise = false;                    // the SPU noise generator instead of a wave
    int noise_clock = 0, noise_timer = 0;
    uint16_t noise_level = 0;
    int pan_offset = 0;                    // the patch's pan, 0x40 = none (angle units, see voice levels)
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
    uint8_t prog = 0, bank = 0, vol = 100, expr = 127, pan = 64, rpn_l = 127, rpn_m = 127;
    uint8_t sel_hi = 0, sel_lo = 0;           // CC30 / CC62: Konami function selector
    // Portamento: CC65 on, CC5 time (driver ticks), the key it slides from (CC84; every
    // note and glide sets it; -1 after a reset, as the driver's 0xFF).
    int8_t porta_time = 0, last_key = -1;
    bool porta = false;
    int8_t vib_depth = 0;                     // vibrato: CC1 depth, CC21 rate, CC26 delay (ticks)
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
    double shift = 0;       // semitones (0x46)
    // Instance rules (sequence header): byte 0 class, byte 1 priority, byte 6 instance limit.
    int cls = 0, prio = 0;
    uint64_t order = 0;     // start order (older = smaller)
    bool stopping = false;  // stopped or replaced: its voices only release
};

// kind 0 bank chain, 1 play, 2 reset (state load), 3 stop (0x44), 4 pitch (0x46), 5 update (others), 6 stop all (0x53)
struct Cmd { int kind = 0; uint32_t id = 0, key = 0, a = 0, c = 0; std::vector<std::shared_ptr<Bank>> banks; };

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
    Seq seqs[64];
    Voice voices[MAX_VOICES];
    uint64_t age = 0, seq_order = 0;
    int peak_voices = 0;
    uint64_t inst_missing = 0;
    std::map<uint32_t, uint64_t> missing_ids;
    // The driver's built-in waveforms (6 one-block looping waves it puts in SPU RAM), used for
    // programs no bank provides; read from the disc's MODNCD.IPK (see load_builtins).
    std::shared_ptr<Bank> builtin;
    bool builtin_tried = false;
    void load_builtins(Iso& iso);

    // Output.
    bool live = false;
    std::thread th;
    std::atomic<bool> stop{false};
    std::string device_info;
    std::FILE* wav = nullptr;
    uint64_t wav_frames = 0;
    std::vector<float> scratch;

    void rebuild();
    void apply(Cmd& c);
    bool matches(const Seq& s, const Cmd& c) const;
    void stop_seq(int si);
    void start_se(const Cmd& c);
    void konami(int si, Seq& s, Track& t, int ch, uint32_t key, int value);
    void seq_event(int si, Seq& s, Track& t);
    void note_on(int si, Seq& s, int ch, int key, int vel);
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
                int sl = bank_slot(nb->type);
                slot_bank[sl] = nb;
                for (uint32_t i = 0; i < nb->insts.size(); i++)
                    reg[(uint32_t)(nb->insts[i].bank & 0xFE) << 8 | (nb->insts[i].prog & 0xFE)] = {sl, i};
            }
            rebuild();
            break;
        case 1: start_se(c); break;
        case 2:   // (state load: the banks are loaded again after this, from a clean registry)
            for (auto& s : seqs) s = Seq{};
            for (auto& v : voices) v = Voice{};
            banks.clear();
            reg.clear();
            for (auto& b : slot_bank) b.reset();
            rebuild();
            break;
        case 3:
            for (int i = 0; i < 64; i++) if (matches(seqs[i], c)) stop_seq(i);
            break;
        case 6:
            for (int i = 0; i < 64; i++) if (seqs[i].on) stop_seq(i);
            break;
        case 4: {
            int v = (int)(c.a & 0x3FFF);
            if (v & 0x2000) v -= 0x4000;
            for (int i = 0; i < 64; i++)
                if (matches(seqs[i], c)) { seqs[i].shift = v / 128.0; for (int ch = 0; ch < 16; ch++) update_pitch(i, ch); }
            break;
        }
        case 5:
            for (auto& s : seqs) if (matches(s, c)) { s.dist = distance_of(c.a); s.trim = trim_of(c.a); s.angle = angle_of(c.a); }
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
    for (int i = 0; i < 64; i++) {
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
    for (int i = 0; i < 64; i++) if (!seqs[i].on) { si = i; break; }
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
    s.dist = distance_of(c.a);
    s.angle = angle_of(c.a);
    s.trim = trim_of(c.a);
    s.hdr_trim = (int8_t)(h[7] << 1) >> 1;
    s.hdr_prog = (int16_t)(h[4] | h[5] << 8);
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
            case 0x90: if (b) note_on(si, s, ch, a, b); else note_off(si, ch, a); break;
            case 0xB0:
                switch (a) {
                    case 1: c.vib_depth = (int8_t)b; break;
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

void SoundDriver::note_on(int si, Seq& s, int ch, int key, int vel) {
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
    // A free voice, else the quietest releasing one, else the oldest.
    int vi = -1;
    for (int i = 0; i < MAX_VOICES; i++) if (!voices[i].on) { vi = i; break; }
    if (vi < 0) {
        uint64_t best = UINT64_MAX;
        for (int i = 0; i < MAX_VOICES; i++) {
            uint64_t score = (voices[i].env.phase == 3 ? 0 : (1ull << 62)) + voices[i].age;
            if (score < best) { best = score; vi = i; }
        }
    }
    Voice& v = voices[vi];
    v = Voice{};
    v.on = true;
    v.seq = si; v.chan = ch; v.key = key;
    v.age = ++age;
    v.bank = bank;
    v.blk = v.loop = start;
    v.end = (uint32_t)bank->d.size();
    uint32_t adsr;
    if (w) {
        v.rate_ratio = (double)w->rate / rate;
        v.root = p->root;
        v.patch_vol = p->vol;
        v.pan_offset = (int)p->pan - 64;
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
    for (int done = 0; done < frames;) {
        int n = std::min(64, frames - done);
        // Sequencers: events due by the end of this slice.
        for (int si = 0; si < 64; si++) {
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
            v7 = v7 * v.patch_vol / 127;
            v7 = v7 * (127 - std::min(127, sq.dist)) / 127;
            int t = sq.trim + sq.hdr_trim;
            t = std::clamp(t < 0 ? t * 2 : t * 4, -128, 255);
            float level = (float)(std::max(0.0, trimmed(v7, t)) / 16383.0);
            float pl, pr;
            pan_levels((sq.angle + c.pan + v.pan_offset) * 16, pl, pr);
            float l = level * pl, r = level * pr;
            float* o = out + (size_t)done * 2;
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
                if (v.finished || v.env.phase == 4) { v.on = false; v.bank.reset(); break; }
            }
        }
        done += n;
    }
    for (int i = 0; i < frames * 2; i++) {   // soft limit
        float x = out[i];
        out[i] = x / (1.0f + std::fabs(x) * 0.25f);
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
        if (name.find("sddrv_mn") == std::string::npos || m.size() < 0x60) continue;
        uint32_t phoff = u32(&m[0x1C]);
        if (phoff + 64 > m.size()) return;
        uint32_t seg = u32(&m[phoff + 32 + 4]);
        if ((size_t)seg + 0x28188 + 0x80 > m.size()) return;
        auto b = std::make_shared<Bank>();
        b->d.assign(m.begin() + seg + 0x28188, m.begin() + seg + 0x28188 + 0x80);
        for (int k = 0; k < 6; k++) if (b->d[k * 16 + 1] != 0x07) return;   // (not this driver version)
        builtin = b;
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
        case 0x40: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E:
        case 0x51: case 0x52: case 0x54:
            return;                     // (driver settings / loads / queries)
        default: x.kind = 5; break;     // parameter update of running effects
    }
    x.id = cmd & 0xFFF;
    x.key = (cmd >> 12) & 0xFFF;
    x.a = a;
    x.c = c;
    std::lock_guard<std::mutex> l(s->mtx);
    s->pending.push_back(std::move(x));
}

void snd_stop_all(SoundDriver* s) {
    if (!s) return;
    std::lock_guard<std::mutex> l(s->mtx);
    s->load_log.clear();
    Cmd x;
    x.kind = 2;
    s->pending.push_back(std::move(x));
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
    std::snprintf(b, sizeof b, "sound: %llu bank loads, %llu effects played, %llu not found in the loaded banks, %llu notes without an instrument, peak %d voices",
                  (unsigned long long)s->banks_loaded, (unsigned long long)s->se_played.load(),
                  (unsigned long long)s->se_missing.load(), (unsigned long long)s->inst_missing, s->peak_voices);
    std::string r = b;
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
