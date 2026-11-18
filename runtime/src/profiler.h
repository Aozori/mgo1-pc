// Sampling profiler (debugging; MGO_PROFILE=1): a background thread pauses the
// emulation thread about every millisecond and counts where it is. At the end the
// samples go to a file as module-relative addresses (RVAs) for
// tools/profile_report.py, which names them with llvm-symbolizer.
#pragma once
#include <string>

// MGO_PROFILE_GS=1 samples the GS worker threads (each registers itself) instead
// of the emulation thread.
void profiler_start(bool this_thread);          // call from the emulation thread
void profiler_add_thread();                     // sample the calling thread too
void profiler_stop(const std::string& path);    // writes "count rva" lines
