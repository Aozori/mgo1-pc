// Crash reports for support: an unhandled exception (any thread), abort() / std::terminate,
// or the emulator stopping on something it doesn't support writes
// crash_YYYYMMDD_HHMMSS.txt (what happened, where, the emulator's state, the end of the
// run's log) and, for exceptions, a minidump (.dmp, dbghelp) next to it.
#pragma once
#include <functional>
#include <string>

// dir: where reports go (created if needed; "" = the current folder). state: the
// emulator's state as text (VBlank, pc, thread...), read when a report is written.
// log: the file the console output goes to (--log), whose end goes into reports.
void crash_install(const std::string& dir, const std::string& log, std::function<std::string()> state);
// A report without an exception (the emulator halted); returns the file written ("" if none).
std::string crash_report(const std::string& what);

// Opts the process out of Windows power throttling (EcoQoS): on hybrid CPUs (P- and
// E-cores) a process Windows thinks is in the background (unfocused window, console run)
// can be moved to the E-cores and slowed down, and Windows 11 ignores its timer
// resolution request when its window is covered. Both would cost frames.
void no_power_throttling();
