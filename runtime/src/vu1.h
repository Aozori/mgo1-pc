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

struct Vu1 {
    Gs& gs;
    explicit Vu1(Gs& g);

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
    }
    std::string hang_dump;                   // write code + data + registers here at the first hang (debugging)
    uint32_t recent[32] = {};                // last executed pcs (ring)

    // Results with a visible latency (no stall): MAC/status and clip flags appear
    // 4 instructions after the FMAC op that produced them; Q 7 (DIV/SQRT) or 13
    // (RSQRT) instructions after issue, or at WAITQ. Microcode relies on this.
    struct Pending { uint64_t at; int kind; uint32_t value; };   // kind 0 = MAC (+status), 1 = clip, 2 = FSSET sticky bits
    std::vector<Pending> pending;
    uint64_t tick = 0;
    uint32_t clip_shadow = 0;                // clip including not-yet-visible CLIP results
    float q_next = 0;
    uint64_t q_ready = 0;
    bool q_pending = false;
    void settle(bool all);
    void set_q(float v, int latency);

  private:
    bool exec_lower(uint32_t w, uint32_t pc_now, bool& branch, uint32_t& target);
    void xgkick(uint32_t addr_qw);
};
