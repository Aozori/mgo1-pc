// VU1 in micro mode: runs the microprograms VIF1 uploads (MPG) and starts
// (MSCAL/MSCALF/MSCNT). Programs run to their E-bit instantly, without pipeline
// timing: results are visible to the next instruction, Q/P are updated at once.
// Within one instruction pair the lower op reads registers before the upper
// op's result is written (as on hardware). XGKICK sends a GIF packet from VU1
// memory through PATH1.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct Gs;
struct VuJit;

struct Vu1 {
    Gs& gs;
    explicit Vu1(Gs& g);
    ~Vu1();
    Vu1(const Vu1&) = delete;
    Vu1& operator=(const Vu1&) = delete;

    float vf[32][4] = {};
    uint16_t vi[16] = {};
    float acc[4] = {};
    float q = 0, p = 0, i = 0, r = 1.0f;
    uint32_t status = 0, mac = 0, clip = 0;
    uint32_t pc = 0;                         // bytes into micro memory
    uint64_t programs = 0, instructions = 0, kicks = 0, errors = 0;
    uint64_t trace_program = 0, trace_until = 0;   // debugging: print register changes for runs [trace_program, trace_until]

    void run(uint32_t start_bytes);          // start_bytes = 0xFFFFFFFF: continue (MSCNT)

    // Memories this core runs on: VU1's (16 KB code, 16 KB data) by default; the
    // second instance is VU0 in micro mode (4 KB code, 4 KB data, no XGKICK).
    uint8_t* code_mem = nullptr;
    uint8_t* data_mem = nullptr;
    uint32_t code_mask = 16 * 1024 - 1;      // bytes
    uint32_t data_qw_mask = 1024 - 1;        // quadwords
    bool is_vu0 = false;
    void attach(uint8_t* code, uint32_t code_bytes, uint8_t* data, uint32_t data_bytes, bool vu0) {
        code_mem = code; data_mem = data; code_mask = code_bytes - 1; data_qw_mask = data_bytes / 16 - 1; is_vu0 = vu0;
        code_gen++;
    }

    // Recompiler (vu_jit.cpp): blocks of microcode translated to x86-64 the first
    // time they run. Anything that writes code memory bumps code_gen, and blocks
    // compare their source words again when it has changed.
    uint32_t code_gen = 1;
    bool jit_enabled = true;                 // MGO_VU_JIT=0: interpreter only
    VuJit* jit = nullptr;
    uint64_t jit_pairs = 0;                  // instruction pairs run as compiled code

    // A pending upper-op result: written after the lower op of the same pair has run.
    struct Write {
        int target = -1;    // vf index, 32 = ACC, -1 = none
        uint32_t mask = 0;  // dest bits: 8 = x, 4 = y, 2 = z, 1 = w
        float v[4] = {};
        bool flags = false; // update MAC/status from this result
    };

    std::string hang_dump;                   // write code + data + registers here at the first hang (debugging)
    uint32_t recent[32] = {};                // last executed pcs (ring)

    // Results with a visible latency (no stall): MAC/status and clip flags appear
    // 4 instructions after the FMAC op that produced them; Q 7 (DIV/SQRT) or 13
    // (RSQRT) instructions after issue, or at WAITQ. Microcode relies on this.
    struct Pending { uint64_t at; int kind; uint32_t value; };   // kind 0 = MAC (+status), 1 = clip, 2 = FSSET sticky bits
    // At most a few results are in flight (4-instruction latency), so a small
    // fixed queue (plain data: savestates/captures store it as is).
    struct PendingQueue {
        Pending e[32];
        uint32_t n = 0;
        void push_back(const Pending& p) { if (n < 32) e[n++] = p; }
        size_t size() const { return n; }
        Pending& operator[](size_t k) { return e[k]; }
        void resize(size_t k) { n = (uint32_t)k; }
        void clear() { n = 0; }
    } pending;
    uint64_t tick = 0;
    uint32_t clip_shadow = 0;                // clip including not-yet-visible CLIP results
    float q_next = 0;
    uint64_t q_ready = 0;
    bool q_pending = false;
    void settle(bool all);
    void set_q(float v, int latency);

    // While a program runs, results in flight live in a ring indexed by the
    // instruction count they land at (always issue + 4); `pending` above only
    // carries entries from older savestates. Both are empty between programs.
    struct Slot { uint32_t has = 0, mac = 0, clip = 0, fsset = 0; };   // has: 1 MAC, 2 clip, 4 FSSET
    Slot ring[8];
    void apply_slot(Slot& s) {
        if (s.has & 1) {
            mac = s.mac;
            uint32_t st = (s.mac & 0xF ? 1u : 0) | (s.mac & 0xF0 ? 2u : 0);
            status = (status & 0xFC0) | st | (st << 6);
        }
        if (s.has & 2) clip = s.clip;
        if (s.has & 4) status = (status & 0x3F) | s.fsset;   // after the FMAC flags of the same instruction
        s.has = 0;
    }
    void push_mac(uint32_t v) { Slot& s = ring[(tick + 4) & 7]; s.has |= 1; s.mac = v; }
    void push_clip(uint32_t v) { Slot& s = ring[(tick + 4) & 7]; s.has |= 2; s.clip = v; }
    void push_fsset(uint32_t v) { Slot& s = ring[(tick + 4) & 7]; s.has |= 4; s.fsset = v; }

    void commit(const Write& wr);            // upper result + MAC flags, after the lower op

    // Called from compiled code for the operations it leaves to the interpreter
    // (tick is stored first, so latencies and flag slots match).
    static void jit_lower(Vu1* u, uint32_t lower, uint32_t pc);
    static void jit_upper(Vu1* u, uint32_t upper, uint32_t pc, Write* wr);
    static void jit_commit(Vu1* u, Write* wr);
    static void jit_land(Vu1* u, Slot* s);

  private:
    bool exec_lower(uint32_t w, uint32_t pc_now, bool& branch, uint32_t& target);
    void xgkick(uint32_t addr_qw);
};
