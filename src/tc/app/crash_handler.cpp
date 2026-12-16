#include "tc/app/crash_handler.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>

#include "tc_build_info.h"

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#include <csignal>
#else
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <sys/utsname.h>
#include <unistd.h>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define TC_HAVE_BACKTRACE 1
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#endif
#endif

namespace tc::app::crash {

namespace {

// Everything the handler writes is prepared here beforehand: it may not allocate.
char g_path[4096] = {};
char g_header[4096] = {};
constexpr std::size_t kContext = 8192;
char g_context[2][kContext] = {};
std::atomic<int> g_contextIndex{0};
std::atomic<bool> g_inHandler{false};
std::atomic<bool> g_installed{false};
std::string g_pathString;
std::terminate_handler g_oldTerminate = nullptr;

void copyTo(char* dst, std::size_t cap, const std::string& s) {
    const std::size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    std::memcpy(dst, s.data(), n);
    dst[n] = 0;
}

// The civil date of a day count since 1970-01-01 (H. Hinnant's algorithm): plain arithmetic, safe
// in a signal handler.
void civil(std::int64_t days, int& y, unsigned& m, unsigned& d) {
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(days - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<int>(yoe + era * 400 + (m <= 2 ? 1 : 0));
}

// A small fixed buffer the handler formats into.
struct Out {
    char buf[512];
    std::size_t n = 0;
    void add(const char* s) {
        while (*s && n < sizeof(buf) - 1) buf[n++] = *s++;
    }
    void dec(std::uint64_t v, int width = 0) {
        char t[24];
        int k = 0;
        do {
            t[k++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v && k < 23);
        while (k < width && k < 23) t[k++] = '0';
        while (k && n < sizeof(buf) - 1) buf[n++] = t[--k];
    }
    void hex(std::uint64_t v) {
        add("0x");
        char t[17];
        int k = 0;
        do {
            const unsigned digit = static_cast<unsigned>(v & 15);
            t[k++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + digit - 10);
            v >>= 4;
        } while (v && k < 16);
        while (k && n < sizeof(buf) - 1) buf[n++] = t[--k];
    }
    void time(std::int64_t t) {
        int y;
        unsigned m, d;
        const std::int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400;
        const std::int64_t secs = t - days * 86400;
        civil(days, y, m, d);
        dec(static_cast<std::uint64_t>(y), 4);
        add("-");
        dec(m, 2);
        add("-");
        dec(d, 2);
        add(" ");
        dec(static_cast<std::uint64_t>(secs / 3600), 2);
        add(":");
        dec(static_cast<std::uint64_t>(secs / 60 % 60), 2);
        add(":");
        dec(static_cast<std::uint64_t>(secs % 60), 2);
        add(" UTC");
    }
};

#if defined(_WIN32)
using Fd = HANDLE;
Fd openReport() {
    return CreateFileA(g_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}
bool valid(Fd f) { return f != INVALID_HANDLE_VALUE; }
void put(Fd f, const char* s, std::size_t n) {
    DWORD written = 0;
    WriteFile(f, s, static_cast<DWORD>(n), &written, nullptr);
}
void closeReport(Fd f) { CloseHandle(f); }
void putErr(const char* s) {
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), s, static_cast<DWORD>(std::strlen(s)), &written, nullptr);
}
#else
using Fd = int;
Fd openReport() { return ::open(g_path, O_WRONLY | O_CREAT | O_TRUNC, 0644); }
bool valid(Fd f) { return f >= 0; }
void put(Fd f, const char* s, std::size_t n) {
    while (n) {
        const ssize_t w = ::write(f, s, n);
        if (w <= 0) return;
        s += w;
        n -= static_cast<std::size_t>(w);
    }
}
void closeReport(Fd f) { ::close(f); }
void putErr(const char* s) { put(2, s, std::strlen(s)); }
pthread_t g_mainThread;
#endif

void put(Fd f, const char* s) { put(f, s, std::strlen(s)); }

// Writes the report: `what` (the signal or exception), the fault address when known, the stack
// of the crashing thread, then the context.
void writeReport(const char* what, const void* address, const void* const* frames, int frameCount) {
    const Fd f = openReport();
    if (!valid(f)) {
        putErr("tech-comper crashed; the crash report couldn't be written\n");
        return;
    }
    put(f, "tech-comper crash report\n\n");
    put(f, g_header);
    Out o;
    o.add("Crashed:  ");
    o.time(static_cast<std::int64_t>(std::time(nullptr)));
    o.add("\nReason:   ");
    put(f, o.buf, o.n);
    put(f, what);
    if (address) {
        Out a;
        a.add(" at address ");
        a.hex(reinterpret_cast<std::uintptr_t>(address));
        put(f, a.buf, a.n);
    }
#if !defined(_WIN32)
    put(f, pthread_equal(pthread_self(), g_mainThread) ? "\nThread:   the main (UI) thread\n" : "\nThread:   a worker thread\n");
#else
    put(f, "\n");
#endif
    put(f, "\nStack (innermost first):\n");
#if defined(_WIN32)
    for (int i = 0; i < frameCount; ++i) {
        Out line;
        line.add("  ");
        HMODULE module = nullptr;
        char name[MAX_PATH] = {};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(frames[i]), &module) &&
            GetModuleFileNameA(module, name, MAX_PATH)) {
            const char* base = std::strrchr(name, '\\');
            line.add(base ? base + 1 : name);
            line.add("+");
            line.hex(reinterpret_cast<std::uintptr_t>(frames[i]) - reinterpret_cast<std::uintptr_t>(module));
        } else {
            line.hex(reinterpret_cast<std::uintptr_t>(frames[i]));
        }
        line.add("\n");
        put(f, line.buf, line.n);
    }
#elif defined(TC_HAVE_BACKTRACE)
    // The faulting instruction first (from the signal's registers): unwinding from the handler may
    // skip it (a leaf function without a frame record on arm64), so the function that crashed is
    // named even then.
    if (frames && frameCount > 0) {
        put(f, "  at: ");
        backtrace_symbols_fd(const_cast<void* const*>(frames), frameCount, f);
    }
    void* stack[128];
    const int n = backtrace(stack, 128);
    backtrace_symbols_fd(stack, n, f);
#else
    (void)frames;
    (void)frameCount;
    put(f, "  (no stack traces on this platform)\n");
#endif
    put(f, "\nState:\n");
    put(f, g_context[g_contextIndex.load(std::memory_order_acquire) & 1]);
    put(f, "\n");
    closeReport(f);
    putErr("tech-comper crashed; crash report: ");
    putErr(g_path);
    putErr("\n");
}

const char* signalName(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV (invalid memory access)";
    case SIGABRT: return "SIGABRT (aborted)";
    case SIGFPE: return "SIGFPE (arithmetic error)";
    case SIGILL: return "SIGILL (illegal instruction)";
#if !defined(_WIN32)
    case SIGBUS: return "SIGBUS (bus error)";
#endif
    default: return "a fatal signal";
    }
}

void onTerminate() {
    // Not a signal handler: formatting the message may allocate.
    std::string what = "std::terminate";
    if (std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            what = std::string("uncaught exception: ") + x.what();
        } catch (...) {
            what = "uncaught exception (not a std::exception)";
        }
    }
    if (!g_inHandler.exchange(true)) writeReport(what.c_str(), nullptr, nullptr, 0);
    // The abort that follows reaches the signal handler, which sees g_inHandler and only passes
    // it on.
    if (g_oldTerminate) g_oldTerminate();
    std::abort();
}

#if defined(_WIN32)
LPTOP_LEVEL_EXCEPTION_FILTER g_oldFilter = nullptr;
using SignalFn = void (*)(int);
SignalFn g_oldAbort = SIG_DFL;

LONG WINAPI onException(EXCEPTION_POINTERS* ep) {
    if (!g_inHandler.exchange(true)) {
        void* frames[62];
        const USHORT n = CaptureStackBackTrace(0, 62, frames, nullptr);
        char what[64];
        Out o;
        o.add("exception ");
        o.hex(ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0);
        std::memcpy(what, o.buf, o.n);
        what[o.n] = 0;
        writeReport(what, ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr, frames, n);
    }
    return g_oldFilter ? g_oldFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

void onAbort(int sig) {
    if (!g_inHandler.exchange(true)) {
        void* frames[62];
        const USHORT n = CaptureStackBackTrace(0, 62, frames, nullptr);
        writeReport(signalName(sig), nullptr, frames, n);
    }
    std::signal(SIGABRT, g_oldAbort);
    std::raise(SIGABRT);
}
#else
constexpr int kSignals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};
struct sigaction g_old[sizeof(kSignals) / sizeof(kSignals[0])];

// The program counter of the faulting instruction, from the signal's saved registers (null where
// the layout isn't known here).
const void* faultPc(void* context) {
    if (!context) return nullptr;
    auto* uc = static_cast<ucontext_t*>(context);
#if defined(__APPLE__) && defined(__aarch64__)
    return reinterpret_cast<const void*>(uc->uc_mcontext->__ss.__pc);
#elif defined(__APPLE__) && defined(__x86_64__)
    return reinterpret_cast<const void*>(uc->uc_mcontext->__ss.__rip);
#elif defined(__linux__) && defined(__x86_64__)
    return reinterpret_cast<const void*>(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
    return reinterpret_cast<const void*>(uc->uc_mcontext.pc);
#else
    (void)uc;
    return nullptr;
#endif
}

void onSignal(int sig, siginfo_t* info, void* context) {
    if (!g_inHandler.exchange(true)) {
        const void* pc = sig == SIGABRT ? nullptr : faultPc(context);  // abort's is inside libc: the stack says it
        writeReport(signalName(sig), sig == SIGABRT || !info ? nullptr : info->si_addr, pc ? &pc : nullptr, pc ? 1 : 0);
    }
    // Hand the crash to whatever handled it before (the default ends the process; ASan prints its
    // report). A fault raised by the CPU (si_code > 0) happens again on return, now going to the
    // old handler with its real details; others are raised again.
    for (std::size_t i = 0; i < sizeof(kSignals) / sizeof(kSignals[0]); ++i)
        if (kSignals[i] == sig) sigaction(sig, &g_old[i], nullptr);
    if (sig != SIGABRT && info && info->si_code > 0) return;
    raise(sig);
}
#endif

std::string readCpuName() {
#if defined(__linux__)
    std::ifstream in("/proc/cpuinfo");
    std::string line;
    while (std::getline(in, line))
        if (line.rfind("model name", 0) == 0 || line.rfind("Model", 0) == 0) {
            const auto colon = line.find(':');
            if (colon != std::string::npos) return line.substr(line.find_first_not_of(" \t", colon + 1));
        }
#elif defined(__APPLE__)
    char name[256] = {};
    std::size_t size = sizeof(name);
    if (sysctlbyname("machdep.cpu.brand_string", name, &size, nullptr, 0) == 0) return name;
#endif
    return "unknown CPU";
}

}  // namespace

const char* version() { return TC_VERSION; }
const char* commit() { return TC_GIT_COMMIT; }

std::string systemDescription() {
    std::string os;
#if defined(_WIN32)
    os = "Windows";
#else
    utsname u{};
    if (uname(&u) == 0) os = std::string(u.sysname) + " " + u.release + " " + u.machine;
    else os = "unknown OS";
#endif
    return os + ", " + readCpuName() + ", " + std::to_string(std::thread::hardware_concurrency()) + " threads";
}

void setContext(const std::string& text) {
    const int next = (g_contextIndex.load(std::memory_order_relaxed) + 1) & 1;
    copyTo(g_context[next], kContext, text);
    g_contextIndex.store(next, std::memory_order_release);
}

bool installed() { return g_installed.load(); }
const std::string& reportPath() { return g_pathString; }

void install(const std::string& path) {
    if (g_installed.exchange(true)) return;
    g_pathString = path;
    copyTo(g_path, sizeof(g_path), path);
    Out started;
    started.time(static_cast<std::int64_t>(std::time(nullptr)));
    std::string header = std::string("Version:  ") + TC_VERSION + " (commit " + TC_GIT_COMMIT + ")\n" + "System:   " + systemDescription() + "\n" +
                         "Started:  " + std::string(started.buf, started.n) + "\n";
#if defined(_WIN32)
    header += "Process:  " + std::to_string(GetCurrentProcessId()) + "\n";
#else
    header += "Process:  " + std::to_string(getpid()) + "\n";
#endif
    copyTo(g_header, sizeof(g_header), header);
    g_oldTerminate = std::set_terminate(onTerminate);
#if defined(_WIN32)
    g_oldFilter = SetUnhandledExceptionFilter(onException);
    g_oldAbort = std::signal(SIGABRT, onAbort);
#else
    g_mainThread = pthread_self();
#if defined(TC_HAVE_BACKTRACE)
    void* warm[4];
    backtrace(warm, 4);  // loads libgcc now: the first call may allocate
#endif
    // A stack of its own for the handler on the main thread, so a stack overflow is reported too.
    static char altStack[1 << 16];
    stack_t ss{};
    ss.ss_sp = altStack;
    ss.ss_size = sizeof(altStack);
    sigaltstack(&ss, nullptr);
    for (std::size_t i = 0; i < sizeof(kSignals) / sizeof(kSignals[0]); ++i) {
        struct sigaction sa {};
        sa.sa_sigaction = onSignal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(kSignals[i], &sa, &g_old[i]);
    }
#endif
}

void crashForTest(const std::string& how) {
    if (how == "abort") std::abort();
    if (how == "throw") {
        try {
            throw std::runtime_error("crash test: an uncaught exception");
        } catch (...) {
            std::terminate();
        }
    }
    // An address the compiler can't see is null-ish: a real fault, not a trap it inserted.
    volatile std::uintptr_t address = 16;
    *reinterpret_cast<volatile int*>(address) = 1;
    std::abort();
}

}  // namespace tc::app::crash
