// High-level emulation of the PS2 EE kernel: syscalls, threads, semaphores.
// Syscall numbers follow the PS2SDK numbering (v1 = number; negative numbers
// are the interrupt-context "i" variants). Unknown syscalls halt with a report.
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "emu.h"

// HleWait (last: savestates keep the others' values): parked by an HLE call (a socket call
// that can't finish yet); woken at Kernel::hle_wake, it runs the hooked call again.
enum class ThreadState { Dormant, Ready, Running, Sleeping, WaitSema, Dead, HleWait };

struct Thread {
    int id = 0;
    uint32_t entry = 0, stack = 0, stack_size = 0, gp = 0;
    int priority = 0;
    ThreadState state = ThreadState::Dormant;
    int wakeup_count = 0;
    int wait_sema = -1;
    Cpu ctx;          // saved registers while not running
};

struct Semaphore {
    int id = 0, count = 0, max_count = 0, init_count = 0;
    uint32_t attr = 0, option = 0;
    bool deleted = false;
};

// A kernel alarm (SetAlarm): handler(id, hsync time, arg) runs in interrupt
// context once `due` (EE cycles) is reached.
struct Alarm { int id = 0; uint64_t due = 0; uint32_t func = 0, arg = 0; };
constexpr uint64_t HSYNC_CYCLES = 18743;   // NTSC line: 294.912 MHz / 15734.26 Hz

struct Kernel {
    Emu& emu;
    std::vector<Thread> threads;   // index = thread id (0 unused)
    std::map<int, Semaphore> semas;
    int current = 0;               // running thread id
    int next_sema = 1;
    std::array<uint8_t, 128> osd_config2{};   // Set/GetOsdConfigParam2 block
    uint32_t heap_start = 0, heap_end = 0;
    std::map<int, uint64_t> syscall_counts;
    std::map<int, uint32_t> user_syscalls;   // installed with SetSyscall(num, handler)
    std::vector<Cpu> syscall_frames;         // caller contexts while a user handler runs

    struct Handler { uint32_t func = 0, arg = 0; };
    std::map<int, std::vector<Handler>> dmac_handlers;   // AddDmacHandler, by channel
    std::map<int, std::vector<Handler>> intc_handlers;   // AddIntcHandler, by cause
    std::vector<Cpu> irq_frames;             // interrupted contexts while a handler runs
    // INTC handlers run as a chain, as the kernel does: when one returns (v0 >= 0) the next
    // registered for that cause runs before the interrupted code resumes (e.g. VBlank end:
    // the game's handler, then libusbkb's key-repeat counter). Per irq_frames entry: the
    // cause and the next handler's index, or cause -1 (not kept in savestates: a state
    // loaded inside a handler finishes that handler alone).
    struct IrqChain { int cause = -1; size_t next = 0; };
    std::vector<IrqChain> irq_chain;
    uint32_t intc_hmask = 0, dmac_hmask = 0;   // causes / channels that have handlers (cached: checked every instruction)
    void refresh_handler_masks();
    uint64_t irqs_delivered = 0;
    std::map<int, uint64_t> intc_delivered;  // by cause
    std::map<int, uint64_t> dmac_delivered;  // by DMA channel (excluding SIF0 packets)
    uint64_t idle_skips = 0, idle_cycles = 0;
    std::map<int, Alarm> alarms;             // by id
    uint64_t alarms_fired = 0;
    const Alarm* due_alarm() const;
    mutable bool alarm_min_ok = false;       // earliest alarm due time is cached (checked every instruction)
    mutable uint64_t alarm_min = 0;
    uint64_t cycles_to_next_alarm() const;
    std::map<int, uint64_t> hle_wake;        // parked threads (HleWait) -> EE cycle to wake them
    void hle_park(uint64_t cycles);          // park the current thread for `cycles`, then it re-runs the hooked call
    bool hle_due() const;
    void enter_handler(uint32_t func, uint32_t a0, uint32_t a1, uint32_t a2);

    // Idle: no thread can run and nothing is pending. Fast-forward devices to the
    // next enabled interrupt; returns false if there is none (a real deadlock).
    bool idle_skip();

    bool in_irq() const { return !irq_frames.empty(); }
    bool irq_pending() const;                // an IOP packet is waiting and a SIF0 handler exists
    // irq_pending(), recomputed only when Devices::irq_epoch moved (or while an IOP
    // packet waits: its receive buffer pointer is in RAM, which any store can change).
    bool irq_pending_cached() const;
    mutable uint64_t irq_seen = ~0ull;
    mutable bool irq_cache = false;
    void deliver_irq();                      // run the SIF0 DMA handler for the next IOP packet
    void irq_return();                       // pc reached IRQ_RETURN_MAGIC
    bool current_runnable() const {   // (checked every instruction)
        ThreadState s = threads[current].state;
        return s == ThreadState::Running || s == ThreadState::Ready;
    }
    std::vector<std::string> log;  // first occurrence of each syscall

    explicit Kernel(Emu& e);
    void boot_main_thread(uint32_t entry);   // thread 1 = main, starts at entry
    void syscall();                          // dispatch cpu.gpr[3] (v1)
    void thread_exit_trap();                 // pc reached THREAD_EXIT_MAGIC
    void user_syscall_return();              // pc reached SYSCALL_RETURN_MAGIC

    // Scheduling
    void reschedule();                       // switch to the highest-priority ready thread
    void switch_to(int tid);
    std::string describe_threads() const;

  private:
    uint32_t arg(int i) const;               // a0..a3 = $4..$7, then t0.. ($8..)
    void ret(uint32_t v);                    // v0
    void ret_s(int32_t v) { ret((uint32_t)v); }
    void note(int num, const std::string& name, const std::string& detail);
};

std::string syscall_name(int num);
