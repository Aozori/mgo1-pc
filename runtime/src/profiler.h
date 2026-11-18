// Sampling profiler (debugging; MGO_PROFILE=1): a background thread pauses the
// emulation thread about every millisecond and counts where it is. At the end the
// samples go to a file as module-relative addresses (RVAs) for
// tools/profile_report.py, which names them with llvm-symbolizer.
#pragma once
#include <string>

void profiler_start();                          // call from the emulation thread
void profiler_stop(const std::string& path);    // writes "count rva" lines
