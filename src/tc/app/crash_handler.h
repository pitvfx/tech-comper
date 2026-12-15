#pragma once

#include <string>

// Crash reports for the app (Qt-free). install() catches fatal signals (SIGSEGV, SIGABRT, SIGBUS,
// SIGFPE, SIGILL; on Windows unhandled exceptions) and uncaught C++ exceptions, writes a report
// (version, commit, OS, CPU, the signal or exception, a stack trace and the context last given to
// setContext) into `reportPath`, then hands the crash on to whatever handled it before (the
// default: the process dies as it would have). Only async-signal-safe calls run in the handler:
// the path, the system description and the context are prepared beforehand.
namespace tc::app::crash {

// Installs the handlers once; `reportPath` is the file a crash writes (its folder must exist).
void install(const std::string& reportPath);
bool installed();
const std::string& reportPath();

// What the report says about the app's state (scene, recent undo steps). Called from the UI
// thread whenever it changes; at most ~8 KB is kept.
void setContext(const std::string& text);

// Version and commit of this build, and a one-line description of the system ("Linux 5.15 x86_64,
// AMD Ryzen 5 5500U, 12 threads").
const char* version();
const char* commit();
std::string systemDescription();

// For the crash test: crash on purpose ("segv", "abort", "throw").
[[noreturn]] void crashForTest(const std::string& how);

}  // namespace tc::app::crash
