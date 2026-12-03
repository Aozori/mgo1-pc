#include "crash.h"

#define NOMINMAX
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   // (SetProcessInformation)
#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <mutex>

#ifndef MGO_VERSION
#define MGO_VERSION "dev"
#endif

namespace {
std::string g_dir, g_log;
std::function<std::string()> g_state;
std::atomic<bool> g_busy{false};

std::string stamp_name(const char* ext) {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char name[64];
    std::strftime(name, sizeof name, "crash_%Y%m%d_%H%M%S", &tm);
    std::filesystem::path p = g_dir.empty() ? std::filesystem::path(name) : std::filesystem::path(g_dir) / name;
    return p.string() + ext;
}

// "module+offset" for a code address.
std::string where(const void* addr) {
    HMODULE m = nullptr;
    char buf[MAX_PATH + 64];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m) && m) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* base = std::strrchr(path, '\\');
        std::snprintf(buf, sizeof buf, "%s+0x%llX", base ? base + 1 : path, (unsigned long long)((const char*)addr - (const char*)m));
    } else {
        std::snprintf(buf, sizeof buf, "0x%p", addr);
    }
    return buf;
}

void write_tail(FILE* f) {
    if (g_log.empty()) return;
    std::fflush(stdout);
    std::fflush(stderr);
    FILE* l = std::fopen(g_log.c_str(), "rb");
    if (!l) return;
    std::fseek(l, 0, SEEK_END);
    long size = std::ftell(l);
    long from = size > 32768 ? size - 32768 : 0;
    std::fseek(l, from, SEEK_SET);
    std::string s(size - from, '\0');
    s.resize(std::fread(s.data(), 1, s.size(), l));
    std::fclose(l);
    std::fprintf(f, "\n--- end of the log (%s) ---\n%s\n", g_log.c_str(), s.c_str());
}

FILE* open_report(std::string& path) {
    if (!g_dir.empty()) { std::error_code ec; std::filesystem::create_directories(g_dir, ec); }
    path = stamp_name(".txt");
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return nullptr;
    std::time_t t = std::time(nullptr);
    char when[64];
    std::tm tm{};
    localtime_s(&tm, &t);
    std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    std::fprintf(f, "mgo1-run %s crash report, %s\n", MGO_VERSION, when);
    return f;
}

void state_section(FILE* f) {
    if (!g_state) return;
    std::string s;
    try { s = g_state(); } catch (...) { s = "(state not available)"; }
    std::fprintf(f, "\n--- emulator state ---\n%s\n", s.c_str());
}

LONG WINAPI on_exception(EXCEPTION_POINTERS* ep) {
    if (g_busy.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;
    std::string path;
    if (FILE* f = open_report(path)) {
        const EXCEPTION_RECORD* r = ep->ExceptionRecord;
        std::fprintf(f, "\nunhandled exception 0x%08lX at %s (thread %lu)\n", r->ExceptionCode, where(r->ExceptionAddress).c_str(), GetCurrentThreadId());
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
            std::fprintf(f, "  %s address 0x%llX\n", r->ExceptionInformation[0] == 0 ? "reading" : r->ExceptionInformation[0] == 1 ? "writing" : "executing",
                         (unsigned long long)r->ExceptionInformation[1]);
        const CONTEXT* c = ep->ContextRecord;
        std::fprintf(f, "  rip %016llX rsp %016llX rbp %016llX\n  rax %016llX rbx %016llX rcx %016llX rdx %016llX\n  rsi %016llX rdi %016llX r8 %016llX r9 %016llX\n",
                     c->Rip, c->Rsp, c->Rbp, c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->R8, c->R9);
        // Return addresses on the stack that point into a loaded module (a rough trace).
        std::fprintf(f, "  stack (code addresses found):");
        const uint64_t* sp = (const uint64_t*)c->Rsp;
        int shown = 0;
        for (int i = 0; i < 2048 && shown < 24; i++) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
            HMODULE m = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)sp[i], &m) && m) {
                std::fprintf(f, "\n    %s", where((const void*)sp[i]).c_str());
                shown++;
            }
        }
        std::fprintf(f, "\n");
        state_section(f);
        write_tail(f);
        std::fclose(f);
    }
    // The minidump (threads, stacks, the memory they point to), for a debugger.
    if (HMODULE dbg = LoadLibraryA("dbghelp.dll")) {
        typedef BOOL(WINAPI * Fn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION,
                                  PMINIDUMP_CALLBACK_INFORMATION);
        if (Fn dump = (Fn)(void*)GetProcAddress(dbg, "MiniDumpWriteDump")) {
            std::string dp = stamp_name(".dmp");
            HANDLE h = CreateFileA(dp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), ep, FALSE};
                dump(GetCurrentProcess(), GetCurrentProcessId(), h,
                     (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory | MiniDumpWithThreadInfo), &mei, nullptr, nullptr);
                CloseHandle(h);
            }
        }
    }
    std::fprintf(stderr, "\n*** mgo1-run crashed: report %s ***\n", path.c_str());
    std::fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;   // (ends the process)
}

void on_abort(int) {
    crash_report("abort() called (a fatal error inside the runtime)");
    std::_Exit(3);
}
}  // namespace

void no_power_throttling() {
    PROCESS_POWER_THROTTLING_STATE st{};
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    st.StateMask = 0;   // (controlled, and off)
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
}

void crash_install(const std::string& dir, const std::string& log, std::function<std::string()> state) {
    g_dir = dir;
    g_log = log;
    g_state = std::move(state);
    SetUnhandledExceptionFilter(on_exception);
    std::signal(SIGABRT, on_abort);
    std::set_terminate([] {
        crash_report("std::terminate (an uncaught C++ exception)");
        std::_Exit(3);
    });
}

std::string crash_report(const std::string& what) {
    if (g_busy.exchange(true)) return "";
    std::string path;
    FILE* f = open_report(path);
    if (!f) { g_busy = false; return ""; }
    std::fprintf(f, "\n%s\n", what.c_str());
    state_section(f);
    write_tail(f);
    std::fclose(f);
    g_busy = false;
    return path;
}
