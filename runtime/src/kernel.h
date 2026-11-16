// High-level emulation of the PS2 EE kernel: syscalls, threads, semaphores.
// Syscall numbers follow the PS2SDK numbering (v1 = number; negative numbers
// are the interrupt-context "i" variants). Unknown syscalls halt with a report.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "emu.h"

enum class ThreadState { Dormant, Ready, Running, Sleeping, WaitSema, Dead };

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
    int id = 0, count = 0, max_count = 0;
    bool deleted = false;
};

struct Kernel {
    Emu& emu;
    std::vector<Thread> threads;   // index = thread id (0 unused)
    std::map<int, Semaphore> semas;
    int current = 0;               // running thread id
    int next_sema = 1;
    uint32_t heap_start = 0, heap_end = 0;
    std::map<int, uint64_t> syscall_counts;
    std::map<int, uint32_t> user_syscalls;   // installed with SetSyscall(num, handler)
    std::vector<Cpu> syscall_frames;         // caller contexts while a user handler runs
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
