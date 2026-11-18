#include "profiler.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
HANDLE g_target = nullptr;
std::atomic<bool> g_running{false};
std::thread g_thread;
std::unordered_map<uint64_t, uint64_t> g_hits;
uint64_t g_samples = 0;

void sampler() {
    timeBeginPeriod(1);
    CONTEXT ctx;
    while (g_running.load()) {
        Sleep(1);
        if (SuspendThread(g_target) == (DWORD)-1) continue;
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_target, &ctx)) { g_hits[ctx.Rip]++; g_samples++; }
        ResumeThread(g_target);
    }
    timeEndPeriod(1);
}
}  // namespace

void profiler_start() {
    if (g_running.load()) return;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_target,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    g_running = true;
    g_thread = std::thread(sampler);
}

void profiler_stop(const std::string& path) {
    if (!g_running.load()) return;
    g_running = false;
    g_thread.join();
    uint64_t base = (uint64_t)GetModuleHandleW(nullptr);
    std::vector<std::pair<uint64_t, uint64_t>> v(g_hits.begin(), g_hits.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    if (FILE* f = std::fopen(path.c_str(), "w")) {
        std::fprintf(f, "# samples %llu\n", (unsigned long long)g_samples);
        for (auto& [rip, n] : v) {
            if (rip >= base && rip < base + 0x10000000ull) std::fprintf(f, "%llu 0x%llx\n", (unsigned long long)n, (unsigned long long)(rip - base));
            else std::fprintf(f, "%llu outside 0x%llx\n", (unsigned long long)n, (unsigned long long)rip);
        }
        std::fclose(f);
    }
    std::printf("profile: %llu samples -> %s\n", (unsigned long long)g_samples, path.c_str());
}
