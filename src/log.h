#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace gta {
// Per-run diagnostics log in <support>/logs/saif-runtime-log.txt (previous runs rotated to .1.txt/.2.txt).
// stdout/stderr are teed into it (home directory redacted); crash signals append a fault report.
void log_start(const std::string& support_dir);
void log_note(const char* line);      // adds a line to the log (and stderr)
void log_game_info(const std::string& game_dir);   // exe size/SHA-256/version match + install folder
std::string log_path();               // current log file
std::string log_dir();
// In-memory ring of the most recent log lines (dev control server). Sequence numbers start at 1 and only grow.
struct LogLine { uint64_t seq; std::string text; };
uint64_t log_ring_last_seq();                                   // seq of the newest line (0 = none yet)
std::vector<LogLine> log_ring_read(uint64_t after_seq);         // all retained lines with seq > after_seq, oldest first
extern uint32_t g_crash_regs[8];       // guest eax,ecx,edx,ebx,esp,ebp,esi,edi at the fault (from the JIT host registers)
extern bool g_crash_has_regs;
extern uint64_t g_crash_addr;          // host fault address
extern uint64_t g_crash_pc;            // host pc at the fault (set before g_crash_hook runs)
extern bool (*g_fault_filter)(uint64_t pc);   // called first thing in the crash handler; true = the fault was handled by ending the process quietly (never returns then)
extern void (*g_crash_hook)();       // called from the crash handler to append guest-side state (main.cpp)
}
