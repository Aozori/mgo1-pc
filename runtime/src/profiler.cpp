#include "profiler.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
std::mutex g_mtx;
std::vector<HANDLE> g_targets;
std::atomic<bool> g_running{false};
std::thread g_thread;
std::unordered_map<uint64_t, uint64_t> g_hits;
uint64_t g_samples = 0;

void sampler() {
    timeBeginPeriod(1);
    CONTEXT ctx;
    std::vector<uint64_t> rips;
    while (g_running.load()) {
        Sleep(1);
        rips.clear();
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            for (HANDLE h : g_targets) {
                if (SuspendThread(h) == (DWORD)-1) continue;
                ctx.ContextFlags = CONTEXT_CONTROL;
                bool ok = GetThreadContext(h, &ctx);
                ResumeThread(h);
                if (ok) rips.push_back(ctx.Rip);
            }
        }
        // (Only after resuming: the map allocates, and a suspended thread may hold the heap lock.)
        for (uint64_t r : rips) { g_hits[r]++; g_samples++; }
    }
    timeEndPeriod(1);
}
}  // namespace

void profiler_add_thread() {
    HANDLE h = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    std::lock_guard<std::mutex> lk(g_mtx);
    g_targets.push_back(h);
}

void profiler_start(bool this_thread) {
    if (g_running.load()) return;
    if (this_thread) profiler_add_thread();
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
