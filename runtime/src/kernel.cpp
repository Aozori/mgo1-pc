#include "kernel.h"

#include <algorithm>
#include <cstdio>
#include <sstream>

#include "decomp/decomp.h"
#include "devices.h"
#include "gs.h"
#include "iop.h"

std::string syscall_name(int n) {
    switch (n) {
        case 0x02: return "SetGsCrt";
        case 0x04: return "Exit";
        case 0x06: return "LoadExecPS2";
        case 0x07: return "ExecPS2";
        case 0x10: return "AddIntcHandler";
        case 0x11: return "RemoveIntcHandler";
        case 0x12: return "AddDmacHandler";
        case 0x13: return "RemoveDmacHandler";
        case 0x14: return "_EnableIntc";
        case 0x15: return "_DisableIntc";
        case 0x16: return "_EnableDmac";
        case 0x17: return "_DisableDmac";
        case 0x18: return "SetAlarm";
        case 0x19: return "ReleaseAlarm";
        case -0x1A: return "_iEnableIntc";
        case -0x1B: return "_iDisableIntc";
        case -0x1C: return "_iEnableDmac";
        case -0x1D: return "_iDisableDmac";
        case -0x1E: return "iSetAlarm";
        case -0x1F: return "iReleaseAlarm";
        case 0x20: return "CreateThread";
        case 0x21: return "DeleteThread";
        case 0x22: return "StartThread";
        case 0x23: return "ExitThread";
        case 0x24: return "ExitDeleteThread";
        case 0x25: return "TerminateThread";
        case 0x29: return "ChangeThreadPriority";
        case -0x2A: return "iChangeThreadPriority";
        case 0x2B: return "RotateThreadReadyQueue";
        case 0x2F: return "GetThreadId";
        case -0x2F: return "iGetThreadId";
        case 0x30: return "ReferThreadStatus";
        case 0x32: return "SleepThread";
        case 0x33: return "WakeupThread";
        case -0x34: return "iWakeupThread";
        case 0x35: return "CancelWakeupThread";
        case -0x36: return "iCancelWakeupThread";
        case 0x37: return "SuspendThread";
        case 0x39: return "ResumeThread";
        case 0x3C: return "SetupThread";
        case 0x3D: return "SetupHeap";
        case 0x3E: return "EndOfHeap";
        case 0x40: return "CreateSema";
        case 0x41: return "DeleteSema";
        case 0x42: return "SignalSema";
        case -0x43: return "iSignalSema";
        case 0x44: return "WaitSema";
        case 0x45: return "PollSema";
        case -0x46: return "iPollSema";
        case 0x47: return "ReferSemaStatus";
        case -0x48: return "iReferSemaStatus";
        case 0x4A: return "SetOsdConfigParam";
        case 0x4B: return "GetOsdConfigParam";
        case 0x6E: return "SetOsdConfigParam2";
        case 0x6F: return "GetOsdConfigParam2";
        case 0x4C: return "GetGsHParam";
        case 0x4D: return "GetGsVParam";
        case 0x4E: return "SetGsHParam";
        case 0x4F: return "SetGsVParam";
        case 0x64: return "FlushCache";
        case -0x68: return "iFlushCache";
        case 0x6B: return "SifStopDma";
        case 0x7C: return "Deci2Call";
        case -0x76: return "iSifDmaStat";
        case -0x77: return "iSifSetDma";
        case -0x78: return "iSifSetDChain";
        case 0x70: return "GsGetIMR";
        case 0x71: return "GsPutIMR";
        case 0x74: return "SetSyscall";
        case 0x76: return "SifDmaStat";
        case 0x77: return "SifSetDma";
        case 0x78: return "SifSetDChain";
        case 0x79: return "SifSetReg";
        case 0x7A: return "SifGetReg";
        case 0x7F: return "GetMemorySize";
        default: return "?";
    }
}

Kernel::Kernel(Emu& e) : emu(e) {
    threads.resize(2);
    // Fake kernel syscall table + trampolines in kernel RAM (unused by the game).
    for (int n = 0; n < KERNEL_SYSCALL_COUNT; n++) {
        uint32_t tramp = KERNEL_TRAMPOLINES + (uint32_t)n * 16;
        emu.mem.write32(tramp + 0, 0x24030000u | (uint32_t)n);   // addiu v1, zero, n
        emu.mem.write32(tramp + 4, 0x0000000Cu);                  // syscall
        emu.mem.write32(tramp + 8, 0x03E00008u);                  // jr ra
        emu.mem.write32(tramp + 12, 0x00000000u);                 // nop
        emu.mem.write32(KERNEL_SYSCALL_TABLE + (uint32_t)n * 4, tramp);
    }
}

uint32_t Kernel::arg(int i) const { return emu.cpu.r32(4 + i); }
void Kernel::ret(uint32_t v) { emu.cpu.set32s(2, v); }

void Kernel::note(int num, const std::string& name, const std::string& detail) {
    uint64_t c = ++syscall_counts[num];
    if (c == 1) {
        std::string line = name + "(" + detail + ")";
        log.push_back(line);
        if (emu.trace_syscalls)
            std::printf("[syscall] %-22s %s  (pc 0x%08X, thread %d)\n", name.c_str(), detail.c_str(),
                        emu.cpu.pc - 4, current);
    }
}

void Kernel::boot_main_thread(uint32_t entry) {
    Thread& t = threads[1];
    t.id = 1;
    t.priority = 1;
    t.state = ThreadState::Running;
    current = 1;
    emu.cpu.pc = entry;
    emu.cpu.cop0[12] = USER_STATUS;
}

static std::string hex(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", v);
    return b;
}

void Kernel::syscall() {
    if (decomp::syscall_hook(emu)) return;   // (a decompiled function in a check: the original's result)
    if (emu.dev) { emu.dev->sync(); emu.dev->irq_epoch++; }
    Cpu& c = emu.cpu;
    int num = (int)(int32_t)c.r32(3);
    std::string name = syscall_name(num);
    std::ostringstream d;

    // Kernel alarms. The SDK replaces SetAlarm/ReleaseAlarm with its own kernel
    // patch (0xFC/0xFE set, 0xFD/0xFF release) that hooks the real kernel's timer
    // interrupt; they are implemented here directly, as are the original numbers.
    switch (num) {
        case 0x18: case -0x1E: case 0xFC: case 0xFE: {   // SetAlarm(hsyncs, handler, arg) -> id
            if (alarms.size() >= 64) { ret_s(-1); return; }
            int id = 0;
            while (alarms.count(id)) id++;
            Alarm a{id, emu.dev->cycles + (uint64_t)(arg(0) & 0xFFFF) * HSYNC_CYCLES, arg(1), arg(2)};
            alarms[id] = a;
            alarm_min_ok = false;
            d << "hsyncs=" << (arg(0) & 0xFFFF) << " cb=" << hex(arg(1)) << " arg=" << hex(arg(2)) << " -> " << id;
            note(num, num >= 0xFC ? (num == 0xFC ? "SetAlarm (SDK patch)" : "iSetAlarm (SDK patch)") : name, d.str());
            ret_s(id);
            return;
        }
        case 0x19: case -0x1F: case 0xFD: case 0xFF: {   // ReleaseAlarm(id)
            int id = (int)arg(0);
            bool found = alarms.erase(id) > 0;
            alarm_min_ok = false;
            d << "id=" << id << (found ? "" : " (not set)");
            note(num, num >= 0xFC ? (num == 0xFD ? "ReleaseAlarm (SDK patch)" : "iReleaseAlarm (SDK patch)") : name, d.str());
            ret_s(found ? id : -1);
            return;
        }
        default: break;
    }

    // A syscall number installed by the program itself (SetSyscall): run the
    // handler on the kernel stack like the real kernel does, then restore the
    // caller's registers (except v0) and resume after the syscall.
    if (auto it = user_syscalls.find(num); it != user_syscalls.end()) {
        d << "-> handler " << hex(it->second) << " a0=" << hex(arg(0)) << " a1=" << hex(arg(1)) << " a2=" << hex(arg(2));
        note(num, "user syscall " + hex((uint32_t)num), d.str());
        syscall_frames.push_back(c);                 // c.pc already points after the syscall
        c.set32s(31, SYSCALL_RETURN_MAGIC);
        c.set32s(29, KERNEL_STACK_TOP - 0x100 * (uint32_t)syscall_frames.size());
        c.branch_pending = false;
        c.pc = it->second;
        return;
    }

    switch (num) {
        case 0x74: {  // SetSyscall(num, handler)
            int n = (int)arg(0);
            user_syscalls[n] = arg(1);
            if (n >= 0 && n < KERNEL_SYSCALL_COUNT)
                emu.mem.write32(KERNEL_SYSCALL_TABLE + (uint32_t)n * 4, arg(1));
            d << "num=" << hex((uint32_t)n) << " handler=" << hex(arg(1));
            ret(0);
            // Log every installation, not just the first SetSyscall call.
            if (emu.trace_syscalls) std::printf("[syscall] SetSyscall             %s\n", d.str().c_str());
            syscall_counts[num]++;
            return;
        }
        case 0x3C: {  // SetupThread(gp, stack, stack_size, args, root)
            uint32_t gp = arg(0), stack = arg(1), size = arg(2), args = arg(3);
            if (stack == 0xFFFFFFFFu) stack = RAM_SIZE - size;
            uint32_t sp = (stack + size - 0x40) & ~0xFu;
            Thread& t = threads[current];
            t.stack = stack; t.stack_size = size; t.gp = gp;
            // argv: argc = 1, argv[0] = this executable's path
            const char* argv0 = "cdrom0:\\MGS\\NET\\MGS3_N.ELF;1";
            uint32_t strs = args + 0x10;
            emu.mem.write32(args, 1);
            emu.mem.write32(args + 4, strs);
            emu.mem.write32(args + 8, 0);
            for (uint32_t i = 0;; i++) { emu.mem.write8(strs + i, (uint8_t)argv0[i]); if (!argv0[i]) break; }
            d << "gp=" << hex(gp) << " stack=" << hex(stack) << " size=" << hex(size) << " args=" << hex(args)
              << " -> sp " << hex(sp);
            ret(sp);
            break;
        }
        case 0x3D: {  // SetupHeap(start, size)
            heap_start = arg(0);
            uint32_t size = arg(1);
            heap_end = (size == 0xFFFFFFFFu) ? threads[current].stack : heap_start + size;
            d << "start=" << hex(heap_start) << " size=" << hex(size) << " -> end " << hex(heap_end);
            ret(heap_start);
            break;
        }
        case 0x3E: ret(heap_end); break;
        case 0x64: case -0x68: d << "mode=" << arg(0); ret(0); break;
        case 0x2F: case -0x2F: ret(current); break;   // (i)GetThreadId
        case 0x7F: ret(RAM_SIZE); break;
        case 0x02: ret(0); break;                                      // SetGsCrt
        case 0x70: case -0x70: ret(emu.gs ? (uint32_t)emu.gs->imr : 0); break;                     // GsGetIMR
        case 0x71: case -0x71: {                                                                  // GsPutIMR(imr) -> old
            uint32_t old = emu.gs ? (uint32_t)emu.gs->imr : 0;
            if (emu.gs) emu.gs->imr = arg(0);
            d << "imr=" << hex(arg(0));
            ret(old);
            break;
        }

        case 0x10: case 0x12: {  // Add{Intc,Dmac}Handler(cause, handler, next, arg)
            auto& table = num == 0x12 ? dmac_handlers : intc_handlers;
            auto& list = table[(int)arg(0)];
            list.push_back(Handler{arg(1), arg(3)});
            refresh_handler_masks();
            d << "cause=" << arg(0) << " handler=" << hex(arg(1)) << " arg=" << hex(arg(3));
            // Log every registration (only the first call per syscall is logged otherwise).
            if (emu.trace_syscalls && syscall_counts[num] > 0)
                std::printf("[syscall] %-24s %s\n", name.c_str(), d.str().c_str());
            ret((uint32_t)list.size());
            break;
        }
        case 0x14: case -0x1A:   // _EnableIntc(cause)
            emu.dev->intc_mask |= 1u << (arg(0) & 31);
            d << "cause=" << arg(0);
            ret(1);
            break;
        case 0x15: case -0x1B:   // _DisableIntc(cause)
            emu.dev->intc_mask &= ~(1u << (arg(0) & 31));
            d << "cause=" << arg(0);
            ret(1);
            break;
        case 0x16: case -0x1C:   // _EnableDmac(channel): D_STAT channel interrupt mask
            emu.dev->d_stat |= 1u << (16 + (arg(0) & 15));
            d << "channel=" << arg(0);
            ret(1);
            break;
        case 0x17: case -0x1D:   // _DisableDmac(channel)
            emu.dev->d_stat &= ~(1u << (16 + (arg(0) & 15)));
            d << "channel=" << arg(0);
            ret(1);
            break;
        case 0x11: case 0x13:
            d << "a0=" << arg(0);
            ret(1);
            break;
        case 0x6B: ret(0); break;                                      // SifStopDma (before an IOP reset)
        case 0x7C: {  // Deci2Call(op, u32* args): dev-kit debug channel. op 0x10 = kputs(args[0]).
            int op = (int)arg(0);
            if (op == 0x10) {
                std::string s = emu.mem.str(emu.mem.read32(arg(1)), 1024);
                while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
                std::printf("[deci2] %s\n", s.c_str());
                ret(0);
                syscall_counts[num]++;
                return;
            }
            d << "op=" << op;
            ret_s(-1);    // no debug interface (retail hardware)
            break;
        }
        case 0x76: case -0x76: ret_s(-1); break;                       // SifDmaStat: transfer already complete
        case 0x78: case -0x78: ret(0); break;                          // SifSetDChain
        case 0x79: emu.iop->set_reg(arg(0), arg(1)); d << "reg=" << hex(arg(0)) << " val=" << hex(arg(1)); ret(0); break;
        case 0x7A: d << "reg=" << hex(arg(0)); ret(emu.iop->get_reg(arg(0))); break;
        case 0x77: case -0x77: {  // SifSetDma(SifDmaTransfer_t* desc, n): {src, dest, size, attr}
            uint32_t desc = arg(0), n = num > 0 ? arg(1) : 1;
            for (uint32_t k = 0; k < n; k++) {
                uint32_t p = desc + k * 16;
                emu.iop->dma_from_ee(emu.mem.read32(p), emu.mem.read32(p + 4), emu.mem.read32(p + 8));
            }
            d << "desc=" << hex(desc) << " n=" << n;
            ret(1);
            break;
        }

        case 0x20: {  // CreateThread(ee_thread_t*)
            uint32_t p = arg(0);
            Thread t;
            t.id = (int)threads.size();
            t.entry = emu.mem.read32(p + 4);
            t.stack = emu.mem.read32(p + 8);
            t.stack_size = emu.mem.read32(p + 0xC);
            t.gp = emu.mem.read32(p + 0x10);
            t.priority = (int)emu.mem.read32(p + 0x14);
            t.state = ThreadState::Dormant;
            threads.push_back(t);
            d << "entry=" << hex(t.entry) << " stack=" << hex(t.stack) << "+" << hex(t.stack_size)
              << " prio=" << t.priority << " -> id " << t.id;
            ret(t.id);
            break;
        }
        case 0x22: {  // StartThread(tid, arg)
            int tid = (int)arg(0);
            if (tid <= 0 || tid >= (int)threads.size()) { ret_s(-1); break; }
            Thread& t = threads[tid];
            if (t.state != ThreadState::Dormant) { ret_s(-1); break; }   // deleted, or already started
            t.ctx = Cpu{};
            t.ctx.pc = t.entry;
            t.ctx.cop0[12] = USER_STATUS;
            t.ctx.set32s(4, arg(1));
            t.ctx.set32s(28, t.gp);
            // Like the real kernel, leave room for the 0x2A0-byte context frame the
            // SDK's StartThread wrapper builds at the top of the stack.
            t.ctx.set32s(29, (t.stack + t.stack_size - 0x2A0) & ~0xFu);
            t.ctx.set32s(31, THREAD_EXIT_MAGIC);
            t.state = ThreadState::Ready;
            d << "id=" << tid << " arg=" << hex(arg(1)) << " entry=" << hex(t.entry);
            ret((uint32_t)tid);   // the real kernel returns the thread id (mrdUPnP checks it)
            note(num, name, d.str());
            reschedule();
            return;
        }
        case 0x23: case 0x24: case 0x25: {  // Exit/ExitDelete/TerminateThread
            // Exit and Terminate leave the thread dormant (it can be started again);
            // ExitDelete frees it. Terminate returns the thread id (mrdUPnP checks it).
            int tid = (num == 0x25) ? (int)arg(0) : current;
            bool ok = tid > 0 && tid < (int)threads.size() && threads[tid].state != ThreadState::Dead;
            if (ok) {
                threads[tid].state = num == 0x24 ? ThreadState::Dead : ThreadState::Dormant;
                threads[tid].wait_sema = -1;
            }
            d << "id=" << tid;
            if (num == 0x25) ret_s(ok ? tid : -1); else ret(0);
            note(num, name, d.str());
            reschedule();
            return;
        }
        case 0x21: {  // DeleteThread(tid): only a dormant thread; frees it (ReferThreadStatus then reads status 0)
            int tid = (int)arg(0);
            bool ok = tid > 0 && tid < (int)threads.size() && threads[tid].state == ThreadState::Dormant;
            if (ok) threads[tid].state = ThreadState::Dead;
            d << "id=" << tid << (ok ? "" : " (not dormant)");
            ret_s(ok ? tid : -1);
            break;
        }
        case 0x29: case -0x2A: {  // ChangeThreadPriority(tid, prio)
            int tid = (int)arg(0) == 0 ? current : (int)arg(0);
            if (tid > 0 && tid < (int)threads.size()) {
                ret(threads[tid].priority);
                threads[tid].priority = (int)arg(1);
            }
            d << "id=" << tid << " prio=" << arg(1);
            note(num, name, d.str());
            if (num > 0) reschedule();
            return;
        }
        case 0x2B: ret(0); break;
        case 0x30: {  // ReferThreadStatus(tid, ee_thread_status_t*)
            int tid = (int)arg(0) == 0 ? current : (int)arg(0);
            if (tid <= 0 || tid >= (int)threads.size()) { ret_s(-1); break; }
            const Thread& t = threads[tid];
            uint32_t st = 0x10, wait_type = 0, wait_id = 0;     // THS_DORMANT
            switch (t.state) {
                case ThreadState::Running: st = 0x01; break;
                case ThreadState::Ready: st = 0x02; break;
                case ThreadState::Sleeping: case ThreadState::HleWait: st = 0x04; wait_type = 1; break;
                case ThreadState::WaitSema: st = 0x04; wait_type = 2; wait_id = (uint32_t)t.wait_sema; break;
                case ThreadState::Dormant: st = 0x10; break;
                case ThreadState::Dead: st = 0; break;   // deleted: a free slot (mrdUPnP waits for this)
            }
            uint32_t p = arg(1);
            if (p) {
                emu.mem.write32(p + 0x00, st);
                emu.mem.write32(p + 0x04, t.entry);
                emu.mem.write32(p + 0x08, t.stack);
                emu.mem.write32(p + 0x0C, t.stack_size);
                emu.mem.write32(p + 0x10, t.gp);
                emu.mem.write32(p + 0x14, (uint32_t)t.priority);
                emu.mem.write32(p + 0x18, (uint32_t)t.priority);
                emu.mem.write32(p + 0x1C, 0);
                emu.mem.write32(p + 0x20, 0);
                emu.mem.write32(p + 0x24, wait_type);
                emu.mem.write32(p + 0x28, wait_id);
                emu.mem.write32(p + 0x2C, (uint32_t)t.wakeup_count);
            }
            d << "id=" << tid << " -> status " << hex(st);
            ret(st);
            break;
        }
        case 0x32: {  // SleepThread
            Thread& t = threads[current];
            ret(0);
            note(num, name, "");
            if (t.wakeup_count > 0) { t.wakeup_count--; return; }
            t.state = ThreadState::Sleeping;
            reschedule();
            return;
        }
        case 0x33: case -0x34: {  // WakeupThread(tid)
            int tid = (int)arg(0);
            d << "id=" << tid;
            ret(0);
            note(num, name, d.str());
            if (tid > 0 && tid < (int)threads.size()) {
                Thread& t = threads[tid];
                if (t.state == ThreadState::Sleeping) t.state = ThreadState::Ready;
                else t.wakeup_count++;
            }
            if (num > 0) reschedule();
            return;
        }
        case 0x35: case -0x36: {  // (i)CancelWakeupThread(tid): clears pending wakeups, returns how many there were
            int tid = (int)arg(0) == 0 ? current : (int)arg(0);
            if (tid <= 0 || tid >= (int)threads.size()) { ret_s(-1); break; }
            ret((uint32_t)threads[tid].wakeup_count);
            threads[tid].wakeup_count = 0;
            break;
        }
        case 0x37: case 0x39: ret(0); break;

        case 0x40: {  // CreateSema(ee_sema_t*)
            uint32_t p = arg(0);
            Semaphore s;
            s.id = next_sema++;
            s.max_count = (int)emu.mem.read32(p + 4);
            s.count = s.init_count = (int)emu.mem.read32(p + 8);
            s.attr = emu.mem.read32(p + 0x10);
            s.option = emu.mem.read32(p + 0x14);
            semas[s.id] = s;
            d << "init=" << s.count << " max=" << s.max_count << " -> id " << s.id;
            ret(s.id);
            break;
        }
        case 0x41: semas[(int)arg(0)].deleted = true; ret(arg(0)); break;
        case 0x42: case -0x43: {  // SignalSema(id)
            int id = (int)arg(0);
            ret(id);
            note(num, name, "id=" + std::to_string(id));
            auto it = semas.find(id);
            if (it == semas.end()) { ret_s(-1); return; }
            int best = 0;
            for (auto& t : threads)
                if (t.state == ThreadState::WaitSema && t.wait_sema == id && (!best || t.priority < threads[best].priority))
                    best = t.id;
            if (best) { threads[best].state = ThreadState::Ready; threads[best].wait_sema = -1; }
            else it->second.count++;
            if (num > 0) reschedule();
            return;
        }
        case 0x44: {  // WaitSema(id)
            int id = (int)arg(0);
            ret(id);
            note(num, name, "id=" + std::to_string(id));
            auto it = semas.find(id);
            if (it == semas.end()) { ret_s(-1); return; }
            if (it->second.count > 0) { it->second.count--; return; }
            threads[current].state = ThreadState::WaitSema;
            threads[current].wait_sema = id;
            reschedule();
            return;
        }
        case 0x45: case -0x46: {  // PollSema(id)
            int id = (int)arg(0);
            auto it = semas.find(id);
            if (it != semas.end() && it->second.count > 0) { it->second.count--; ret(id); }
            else ret_s(-1);
            d << "id=" << id;
            break;
        }
        case 0x47: case -0x48: {  // ReferSemaStatus / iReferSemaStatus(id, ee_sema_t*)
            int id = (int)arg(0);
            auto it = semas.find(id);
            if (it == semas.end()) { ret_s(-1); break; }
            // ee_sema_t: count, max_count, init_count, wait_threads, attr, option.
            // The HTTP library's send thread signals "send done" only when
            // wait_threads > 0, so it has to be the real number of waiters.
            int waiting = 0;
            for (auto& t : threads)
                if (t.state == ThreadState::WaitSema && t.wait_sema == id) waiting++;
            emu.mem.write32(arg(1) + 0x00, (uint32_t)it->second.count);
            emu.mem.write32(arg(1) + 0x04, (uint32_t)it->second.max_count);
            emu.mem.write32(arg(1) + 0x08, (uint32_t)it->second.init_count);
            emu.mem.write32(arg(1) + 0x0C, (uint32_t)waiting);
            emu.mem.write32(arg(1) + 0x10, it->second.attr);
            emu.mem.write32(arg(1) + 0x14, it->second.option);
            ret(id);
            break;
        }

        case 0x4B: {  // GetOsdConfigParam(ConfigParam*): packed u32 of system settings
            // spdif 0, screen 4:3 (0), video RGB (0), japLanguage 1 (non-Japanese),
            // ps1drv 0, version 1 (bits 13-15), language 1 = English (bits 16-20), timezone 0
            uint32_t cfg = (1u << 4) | (1u << 13) | (1u << 16);
            emu.mem.write32(arg(0), cfg);
            d << "-> " << hex(cfg) << " (English, 4:3)";
            ret(0);
            break;
        }
        case 0x4A: case 0x4E: case 0x4F: ret(0); break;
        case 0x6E: case 0x6F: {  // Set/GetOsdConfigParam2(buf, size, offset): the extended settings block
            // (date/time format, daylight saving, ...). Kept in the kernel; all zero = defaults.
            uint32_t buf = arg(0), size = arg(1), off = arg(2);
            for (uint32_t k = 0; k < size && off + k < osd_config2.size(); k++) {
                if (num == 0x6E) osd_config2[off + k] = emu.mem.read8(buf + k);
                else emu.mem.write8(buf + k, osd_config2[off + k]);
            }
            d << "buf=" << hex(buf) << " size=" << size << " offset=" << off;
            ret(0);
            break;
        }
        case 0x4C: case 0x4D: emu.mem.write32(arg(0), 0); emu.mem.write32(arg(1), 0); ret(0); break;

        case 0x04: case 0x06: case 0x07:
            d << "a0=" << hex(arg(0)) << " \"" << emu.mem.str(arg(0)) << "\"";
            note(num, name, d.str());
            emu.halt("program requested " + name + " " + d.str());
            return;

        default:
            d << "a0=" << hex(arg(0)) << " a1=" << hex(arg(1)) << " a2=" << hex(arg(2)) << " a3=" << hex(arg(3));
            note(num, name, d.str());
            {
                char b[96];
                std::snprintf(b, sizeof b, "unimplemented syscall %d (0x%X, %s)", num, (unsigned)num, name.c_str());
                emu.halt(b);
            }
            return;
    }
    note(num, name, d.str());
}

void Kernel::user_syscall_return() {
    if (syscall_frames.empty()) { emu.halt("returned to SYSCALL_RETURN_MAGIC with no syscall frame"); return; }
    uint64_t v0 = emu.cpu.gpr[2].lo;
    emu.cpu = syscall_frames.back();
    syscall_frames.pop_back();
    emu.cpu.gpr[2].lo = v0;
}

void Kernel::thread_exit_trap() {
    if (emu.trace_syscalls) std::printf("[kernel] thread %d returned from its entry function\n", current);
    threads[current].state = ThreadState::Dormant;   // like ExitThread: not deleted, can be started again
    reschedule();
}

void Kernel::switch_to(int tid) {
    if (tid == current) return;
    Thread& cur = threads[current];
    cur.ctx = emu.cpu;
    if (cur.state == ThreadState::Running) cur.state = ThreadState::Ready;
    Thread& nt = threads[tid];
    emu.cpu = nt.ctx;
    nt.state = ThreadState::Running;
    if (emu.trace_syscalls) std::printf("[kernel] switch thread %d -> %d (pc 0x%08X)\n", current, tid, emu.cpu.pc);
    current = tid;
}

void Kernel::reschedule() {
    int best = 0;
    for (auto& t : threads) {
        if (t.id == 0) continue;
        bool runnable = t.state == ThreadState::Ready || t.state == ThreadState::Running;
        if (!runnable) continue;
        // Prefer the current thread on ties (no time slicing).
        if (!best || t.priority < threads[best].priority ||
            (t.priority == threads[best].priority && t.id == current))
            best = t.id;
    }
    if (!best) {
        // Stay on the blocked thread's context: a pending interrupt runs first
        // (ee_step delivers it, or idles until a timer/VBlank raises one).
        if (irq_pending() || emu.dev->cycles_to_next_irq() != UINT64_MAX) return;
        emu.halt("all threads are blocked and no interrupt can wake them\n" + describe_threads());
        return;
    }
    switch_to(best);
}

bool Kernel::idle_skip() {
    uint64_t c = std::min(emu.dev->cycles_to_next_irq(), cycles_to_next_alarm());
    if (c == UINT64_MAX) return false;
    emu.dev->advance(c);
    idle_skips++;
    idle_cycles += c;
    return true;
}

// Enabled + raised INTC causes that have a handler.
void Kernel::refresh_handler_masks() {
    intc_hmask = dmac_hmask = 0;
    for (auto& [cause, list] : intc_handlers) if (!list.empty() && cause >= 0 && cause < 32) intc_hmask |= 1u << cause;
    for (auto& [ch, list] : dmac_handlers) if (!list.empty() && ch >= 0 && ch < 32) dmac_hmask |= 1u << ch;
}

static uint32_t deliverable_intc(const Kernel& k, const Devices& dev) {
    return dev.intc_stat & dev.intc_mask & k.intc_hmask;
}

// Completed DMA channels (D_STAT status & mask) that have a handler. SIF0 (5) is
// driven by IOP packets instead (see deliver_irq).
static uint32_t deliverable_dmac(const Kernel& k, const Devices& dev) {
    return dev.d_stat & (dev.d_stat >> 16) & 0x3FF & ~(1u << 5) & k.dmac_hmask;
}

bool Kernel::irq_pending_cached() const {
    if (!emu.dev) return irq_pending();
    if (emu.dev->irq_epoch != irq_seen || (emu.iop && !emu.iop->to_ee.empty())) {
        irq_cache = irq_pending();
        irq_seen = emu.dev->irq_epoch;
    }
    return irq_cache;
}

void Kernel::hle_park(uint64_t cycles) {
    threads[current].state = ThreadState::HleWait;
    hle_wake[current] = (emu.dev ? emu.dev->cycles : 0) + cycles;
    if (emu.dev) emu.dev->irq_epoch++;
    reschedule();
}

bool Kernel::hle_due() const {
    if (!emu.dev) return false;
    for (auto& [tid, at] : hle_wake) if (at <= emu.dev->cycles) return true;
    return false;
}

bool Kernel::irq_pending() const {
    if (!hle_wake.empty() && hle_due()) return true;
    if (emu.dev && deliverable_intc(*this, *emu.dev)) return true;
    if (emu.dev && deliverable_dmac(*this, *emu.dev)) return true;
    if (due_alarm()) return true;
    if (!emu.iop || emu.iop->to_ee.empty()) return false;
    return (dmac_hmask & (1u << 5)) && emu.iop->ee_receive_buffer() != 0;
}

void Kernel::deliver_irq() {
    // Parked threads whose time came: ready again (they re-run their hooked call).
    if (!hle_wake.empty() && hle_due()) {
        for (auto it = hle_wake.begin(); it != hle_wake.end();) {
            if (it->second <= emu.dev->cycles) {
                if (it->first < (int)threads.size() && threads[it->first].state == ThreadState::HleWait) threads[it->first].state = ThreadState::Ready;
                it = hle_wake.erase(it);
            } else ++it;
        }
        reschedule();
        return;
    }
    // INTC causes first (lowest cause number), then IOP packets (SIF0 DMA).
    if (uint32_t pend = emu.dev ? deliverable_intc(*this, *emu.dev) : 0) {
        int cause = __builtin_ctz(pend);
        emu.dev->intc_stat &= ~(1u << cause);      // the kernel acknowledges INTC_STAT
        const Handler& h = intc_handlers[cause].front();
        enter_handler(h.func, (uint32_t)cause, h.arg, 0);
        irq_chain.resize(irq_frames.size());
        irq_chain.back() = IrqChain{cause, 1};
        intc_delivered[cause]++;
        return;
    }
    // Kernel alarms (SetAlarm): the real kernel runs them from its timer 3 interrupt.
    if (const Alarm* a = due_alarm()) {
        Alarm al = *a;
        alarms.erase(al.id);
        alarm_min_ok = false;
        enter_handler(al.func, (uint32_t)al.id, (uint32_t)((emu.dev->cycles / HSYNC_CYCLES) & 0xFFFF), al.arg);
        alarms_fired++;
        return;
    }
    // Completed DMA channels with a handler (DMAC interrupt).
    if (uint32_t pend = emu.dev ? deliverable_dmac(*this, *emu.dev) : 0) {
        int ch = __builtin_ctz(pend);
        emu.dev->d_stat &= ~(1u << ch);            // the kernel acknowledges D_STAT
        const Handler& h = dmac_handlers[ch].front();
        enter_handler(h.func, (uint32_t)ch, h.arg, 0);
        dmac_delivered[ch]++;
        return;
    }

    EePacket ep = std::move(emu.iop->to_ee.front());
    emu.iop->to_ee.pop_front();
    // Data the IOP writes into EE memory before signalling (e.g. a file I/O record).
    for (size_t i = 0; ep.write_addr && i < ep.write_data.size(); i++)
        emu.mem.write8(ep.write_addr + (uint32_t)i, ep.write_data[i]);
    uint32_t buf = emu.iop->ee_receive_buffer();
    for (size_t i = 0; i < ep.pkt.size(); i++) emu.mem.write8(buf + (uint32_t)i, ep.pkt[i]);

    const Handler& h = dmac_handlers[5].front();
    enter_handler(h.func, 5, h.arg, 0);   // a0 = channel
    irqs_delivered++;
}

// Run an interrupt-context handler(a0, a1, a2) on the IRQ stack; IRQ_RETURN_MAGIC
// restores the interrupted context.
void Kernel::enter_handler(uint32_t func, uint32_t a0, uint32_t a1, uint32_t a2) {
    irq_frames.push_back(emu.cpu);
    Cpu& c = emu.cpu;
    c.set32s(4, a0);
    c.set32s(5, a1);
    c.set32s(6, a2);
    c.set32s(29, IRQ_STACK_TOP - 0x400 * (uint32_t)irq_frames.size());
    c.set32s(31, IRQ_RETURN_MAGIC);
    c.branch_pending = false;
    c.pc = func;
}

const Alarm* Kernel::due_alarm() const {
    if (!emu.dev || alarms.empty()) return nullptr;
    if (!alarm_min_ok) {
        alarm_min = UINT64_MAX;
        for (auto& [id, a] : alarms) alarm_min = std::min(alarm_min, a.due);
        alarm_min_ok = true;
    }
    if (alarm_min > emu.dev->cycles) return nullptr;
    const Alarm* best = nullptr;
    for (auto& [id, a] : alarms)
        if (a.due <= emu.dev->cycles && (!best || a.due < best->due)) best = &a;
    return best;
}

uint64_t Kernel::cycles_to_next_alarm() const {
    uint64_t best = UINT64_MAX;
    for (auto& [id, a] : alarms) best = std::min(best, a.due > emu.dev->cycles ? a.due - emu.dev->cycles : 0);
    for (auto& [tid, at] : hle_wake) best = std::min(best, at > emu.dev->cycles ? at - emu.dev->cycles : 0);
    return best;
}

void Kernel::irq_return() {
    if (irq_frames.empty()) { emu.halt("returned to IRQ_RETURN_MAGIC with no interrupt frame"); return; }
    irq_chain.resize(irq_frames.size());   // (other kinds of handler, or a state loaded inside one: no chain)
    IrqChain& ch = irq_chain.back();
    if (ch.cause >= 0) {
        const auto it = intc_handlers.find(ch.cause);
        if ((int32_t)(uint32_t)emu.cpu.gpr[2].lo >= 0 && it != intc_handlers.end() && ch.next < it->second.size()) {
            const Handler& h = it->second[ch.next++];   // the next handler, on the same frame
            Cpu& c = emu.cpu;
            c.set32s(4, (uint32_t)ch.cause);
            c.set32s(5, h.arg);
            c.set32s(6, 0);
            c.set32s(29, IRQ_STACK_TOP - 0x400 * (uint32_t)irq_frames.size());
            c.set32s(31, IRQ_RETURN_MAGIC);
            c.branch_pending = false;
            c.pc = h.func;
            return;
        }
    }
    irq_chain.pop_back();
    emu.cpu = irq_frames.back();
    irq_frames.pop_back();
    // The handler may have woken a higher-priority thread (iSignalSema/iWakeupThread).
    reschedule();
}

std::string Kernel::describe_threads() const {
    static const char* st[] = {"dormant", "ready", "running", "sleeping", "wait-sema", "dead", "waiting (network)"};
    std::ostringstream o;
    for (auto& t : threads) {
        if (t.id == 0) continue;
        o << "  thread " << t.id << ": prio " << t.priority << ", " << st[(int)t.state];
        if (t.state == ThreadState::WaitSema) o << " (sema " << t.wait_sema << ")";
        char b[32];
        // The running thread: its own registers, not those of an interrupt handler on top of it.
        const Cpu& c = t.id == current ? (irq_frames.empty() ? emu.cpu : irq_frames.front()) : t.ctx;
        std::snprintf(b, sizeof b, ", pc 0x%08X", c.pc);
        o << b;
        // Heuristic backtrace: ra, then stack words that look like return
        // addresses (the instruction 8 bytes earlier is a JAL/JALR).
        auto is_ret = [&](uint32_t a) {
            if (a < 0x00100000 || a >= 0x01000000 || (a & 3)) return false;
            uint32_t w = emu.mem.read32(a - 8);
            return (w >> 26) == 3 || ((w >> 26) == 0 && (w & 0x3F) == 9);
        };
        std::snprintf(b, sizeof b, ", ra 0x%08X, stack:", c.r32(31));
        o << b;
        uint32_t sp = c.r32(29);
        int found = 0;
        for (uint32_t a = sp; a < sp + 0x600 && found < 8 && sp >= 0x00100000 && sp < 0x02000000; a += 4) {
            uint32_t v = emu.mem.read32(a);
            if (is_ret(v)) { std::snprintf(b, sizeof b, " %08X", v); o << b; found++; }
        }
        o << "\n";
    }
    return o.str();
}
