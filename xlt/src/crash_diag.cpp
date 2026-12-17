// SPDX-License-Identifier: MIT
/*
 * crash_diag.cpp — M1.32bs: default-off host crash self-diagnosis.
 *
 * The signal handler only uses async-signal-safe primitives: write(2), sigaltstack state
 * prepared beforehand, and backtrace(3)/backtrace_symbols_fd(3) (documented as best-effort
 * async-signal-safe enough for a fatal crash path; the task requires symbolised frames).
 * No stdio, no malloc, no std::string in the handler.
 */
#include "crash_diag.h"

#include <csignal>
#include <cstdlib>
#include <cstring>

#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include <execinfo.h>
#include <signal.h>

namespace xlt
{

std::atomic<bool> g_crash_diag_active{false};

namespace
{

std::atomic<bool> g_install_attempted{false};
std::atomic<bool> g_in_handler{false};

constexpr unsigned kCrashRingCount = 64;
constexpr unsigned kCrashIrCap = 8192;

struct CrashRingEntry {
    uint64_t pc;
    uint32_t word;
    uint32_t pad;
};

/* Per-thread diagnostic context.  Plain POD: no constructors, so the handler can read it
 * without touching any runtime bookkeeping. */
struct CrashDiagTls {
    unsigned engine_index;
    unsigned engine_count;
    unsigned ring_head; /* total entries pushed (monotonic) */
    uint64_t last_guest_pc;
    char role[32];
    CrashRingEntry ring[kCrashRingCount];
    uint64_t ir_pc;
    unsigned ir_len;
    char ir[kCrashIrCap];
};

thread_local CrashDiagTls t_diag = {};

/* ---- async-signal-safe output helpers ------------------------------------------------ */

void wr_all(int fd, const char *s, unsigned long n)
{
    while (n > 0) {
        const ssize_t r = ::write(fd, s, n);
        if (r <= 0)
            break;
        s += r;
        n -= static_cast<unsigned long>(r);
    }
}

unsigned slen(const char *s)
{
    unsigned n = 0;
    while (s[n] != '\0')
        n++;
    return n;
}

void wstr(int fd, const char *s)
{
    wr_all(fd, s, slen(s));
}

void whex(int fd, uint64_t v, int digits)
{
    char b[2 + 16];
    b[0] = '0';
    b[1] = 'x';
    for (int i = 0; i < digits; i++) {
        const unsigned shift = 4u * static_cast<unsigned>(digits - 1 - i);
        b[2 + i] = "0123456789abcdef"[(v >> shift) & 0xfu];
    }
    wr_all(fd, b, static_cast<unsigned long>(2 + digits));
}

void wdec(int fd, uint64_t v)
{
    char b[24];
    int i = 24;
    if (v == 0) {
        wstr(fd, "0");
        return;
    }
    while (v != 0 && i > 0) {
        b[--i] = static_cast<char>('0' + (v % 10));
        v /= 10;
    }
    wr_all(fd, b + i, static_cast<unsigned long>(24 - i));
}

const char *signal_name(int sig)
{
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGABRT: return "SIGABRT";
    case SIGILL: return "SIGILL";
    default: return "SIG?";
    }
}

const char *si_code_name(int sig, int code)
{
    switch (sig) {
    case SIGSEGV:
        switch (code) {
        case SEGV_MAPERR: return "SEGV_MAPERR";
        case SEGV_ACCERR: return "SEGV_ACCERR";
        default: return "SEGV?";
        }
    case SIGBUS:
        switch (code) {
        case BUS_ADRALN: return "BUS_ADRALN";
        case BUS_ADRERR: return "BUS_ADRERR";
        case BUS_OBJERR: return "BUS_OBJERR";
        default: return "BUS?";
        }
    case SIGILL:
        switch (code) {
        case ILL_ILLOPC: return "ILL_ILLOPC";
        case ILL_ILLOPN: return "ILL_ILLOPN";
        case ILL_ILLADR: return "ILL_ILLADR";
        case ILL_ILLTRP: return "ILL_ILLTRP";
        case ILL_PRVOPC: return "ILL_PRVOPC";
        case ILL_PRVREG: return "ILL_PRVREG";
        case ILL_COPROC: return "ILL_COPROC";
        case ILL_BADSTK: return "ILL_BADSTK";
        default: return "ILL?";
        }
    case SIGABRT:
        return "ABRT";
    default:
        return "?";
    }
}

/* Print host registers from the signal ucontext.  x86_64 and aarch64 have dedicated
 * layouts; other hosts get only pc/sp as far as they are known. */
void print_host_context(int fd, void *uc_void)
{
    wstr(fd, "xlt: CRASH-DIAG host registers: ");
#if defined(__x86_64__)
    ucontext_t *uc = static_cast<ucontext_t *>(uc_void);
    if (uc == nullptr) {
        wstr(fd, "(no ucontext)\n");
        return;
    }
    const greg_t *g = uc->uc_mcontext.gregs;
    struct Reg {
        const char *name;
        int idx;
    };
    static const Reg regs[] = {
        {"rip", REG_RIP}, {"rsp", REG_RSP}, {"rbp", REG_RBP}, {"rax", REG_RAX},
        {"rbx", REG_RBX}, {"rcx", REG_RCX}, {"rdx", REG_RDX}, {"rsi", REG_RSI},
        {"rdi", REG_RDI}, {"r8", REG_R8},  {"r9", REG_R9},   {"r10", REG_R10},
        {"r11", REG_R11}, {"r12", REG_R12}, {"r13", REG_R13}, {"r14", REG_R14},
        {"r15", REG_R15}, {"efl", REG_EFL},
    };
    for (const Reg &r : regs) {
        wstr(fd, r.name);
        wstr(fd, "=");
        whex(fd, static_cast<uint64_t>(g[r.idx]), 16);
        wstr(fd, " ");
    }
    wstr(fd, "\n");
#elif defined(__aarch64__)
    ucontext_t *uc = static_cast<ucontext_t *>(uc_void);
    if (uc == nullptr) {
        wstr(fd, "(no ucontext)\n");
        return;
    }
    const mcontext_t *m = &uc->uc_mcontext;
    for (int i = 0; i < 31; i++) {
        char nb[8] = "x00";
        nb[0] = 'x';
        if (i >= 10) {
            nb[1] = static_cast<char>('0' + i / 10);
            nb[2] = static_cast<char>('0' + i % 10);
            nb[3] = '\0';
        } else {
            nb[1] = static_cast<char>('0' + i);
            nb[2] = '\0';
        }
        wstr(fd, nb);
        wstr(fd, "=");
        whex(fd, static_cast<uint64_t>(m->regs[i]), 16);
        wstr(fd, " ");
        if (i == 8)
            wstr(fd, "\n");
    }
    wstr(fd, "sp=");
    whex(fd, static_cast<uint64_t>(m->sp), 16);
    wstr(fd, " pc=");
    whex(fd, static_cast<uint64_t>(m->pc), 16);
    wstr(fd, "\n");
#else
    (void)uc_void;
    wstr(fd, "(unsupported host architecture)\n");
#endif
}

/* ---- report ---------------------------------------------------------------- */

void crash_diag_report_fd(int fd, int sig, int si_code, uint64_t fault_addr, void *uc, bool bt)
{
    const CrashDiagTls &t = t_diag; /* same thread that crashed: thread_local is safe to read */
    wstr(fd, "xlt: CRASH-DIAG ================ host crash ================\n");
    wstr(fd, "xlt: CRASH-DIAG signal=");
    wstr(fd, signal_name(sig));
    wstr(fd, "(");
    wdec(fd, static_cast<uint64_t>(sig));
    wstr(fd, ") si_code=");
    wstr(fd, si_code_name(sig, si_code));
    wstr(fd, "(");
    wdec(fd, static_cast<uint64_t>(static_cast<unsigned>(si_code)));
    wstr(fd, ") si_addr=");
    whex(fd, fault_addr, 16);
    wstr(fd, "\n");

    wstr(fd, "xlt: CRASH-DIAG thread tid=");
    wdec(fd, static_cast<uint64_t>(::syscall(SYS_gettid)));
    wstr(fd, " role=");
    if (t.role[0] != '\0')
        wstr(fd, t.role);
    else
        wstr(fd, "main");
    wstr(fd, " engine=");
    if (t.engine_count == 0) {
        wstr(fd, "unset");
    } else {
        wdec(fd, t.engine_index);
        wstr(fd, "/");
        wdec(fd, t.engine_count);
    }
    wstr(fd, "\n");

    print_host_context(fd, uc);

    wstr(fd, "xlt: CRASH-DIAG guest_pc=");
    whex(fd, t.last_guest_pc, 16);
    wstr(fd, " recent_guest_blocks=");
    const unsigned total = t.ring_head < kCrashRingCount ? t.ring_head : kCrashRingCount;
    wdec(fd, total);
    wstr(fd, " (newest last):\n");
    for (unsigned k = 0; k < total; k++) {
        const unsigned i = (t.ring_head - total + k) & (kCrashRingCount - 1);
        wstr(fd, "xlt: CRASH-DIAG   guest pc=");
        whex(fd, t.ring[i].pc, 16);
        wstr(fd, " w=");
        whex(fd, static_cast<uint64_t>(t.ring[i].word), 8);
        wstr(fd, "\n");
    }

    if (t.ir_len > 0) {
        wstr(fd, "xlt: CRASH-DIAG current_block_ir pc=");
        whex(fd, t.ir_pc, 16);
        wstr(fd, " len=");
        wdec(fd, static_cast<uint64_t>(t.ir_len));
        wstr(fd, "\n");
        wr_all(fd, t.ir, t.ir_len);
        if (t.ir[t.ir_len - 1] != '\n')
            wstr(fd, "\n");
    }

    if (bt) {
        wstr(fd, "xlt: CRASH-DIAG host backtrace:\n");
        void *frames[64];
        int nf = backtrace(frames, 64);
        if (nf > 0)
            backtrace_symbols_fd(frames, nf, fd);
    }
    wstr(fd, "xlt: CRASH-DIAG ================ end crash ================\n");
}

/* The actual signal handler.  Minimal work: print once, then restore the default action and
 * re-raise so the process terminates with a core dump (the same outcome as without us). */
void crash_diag_handler(int sig, siginfo_t *si, void *uc)
{
    const int fd = 2;
    if (g_in_handler.exchange(true)) {
        /* Nested crash while reporting: let the default action take over at once. */
        ::signal(sig, SIG_DFL);
        ::raise(sig);
        return;
    }
    const uint64_t addr = si != nullptr
                              ? reinterpret_cast<uint64_t>(si->si_addr)
                              : 0ULL;
    const int code = si != nullptr ? si->si_code : 0;
    if (si == nullptr) {
        /* For a synchronous signal raised by kill() there is no fault address; use 0. */
    }
    crash_diag_report_fd(fd, sig, code, addr, uc, true);
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

} // namespace

void crash_diag_install_once()
{
    if (g_install_attempted.exchange(true))
        return;
    const char *env = std::getenv("XLT_CRASH_DIAG");
    if (env == nullptr || env[0] == '\0' || std::strcmp(env, "0") == 0)
        return;

    /* Alternate signal stack: a stack-overflow SIGSEGV must still be reportable. */
    alignas(16) static char alt_stack[64 * 1024];
    stack_t ss;
    std::memset(&ss, 0, sizeof(ss));
    ss.ss_sp = alt_stack;
    ss.ss_size = sizeof(alt_stack);
    ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);

    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_diag_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);

    g_crash_diag_active.store(true, std::memory_order_release);
}

void crash_diag_set_thread_engine(unsigned engine_index, unsigned engine_count)
{
    CrashDiagTls &t = t_diag;
    t.engine_index = engine_index;
    t.engine_count = engine_count;
    if (t.role[0] == '\0') {
        /* Default role for a thread executing an engine slice. */
        std::strncpy(t.role, "xlt-vcpu", sizeof(t.role) - 1);
        t.role[sizeof(t.role) - 1] = '\0';
    }
}

void crash_diag_set_thread_role(const char *role)
{
    CrashDiagTls &t = t_diag;
    if (role == nullptr || role[0] == '\0') {
        t.role[0] = '\0';
        return;
    }
    std::strncpy(t.role, role, sizeof(t.role) - 1);
    t.role[sizeof(t.role) - 1] = '\0';
}

void crash_diag_note_block_slow(uint64_t guest_pc, uint32_t word)
{
    CrashDiagTls &t = t_diag;
    const unsigned i = t.ring_head & (kCrashRingCount - 1);
    t.ring[i].pc = guest_pc;
    t.ring[i].word = word;
    t.ring[i].pad = 0;
    t.ring_head++;
    t.last_guest_pc = guest_pc;
}

void crash_diag_set_current_ir(uint64_t block_pc, const char *ir, unsigned len)
{
    CrashDiagTls &t = t_diag;
    t.ir_pc = block_pc;
    if (ir == nullptr || len == 0) {
        t.ir_len = 0;
        return;
    }
    if (len > kCrashIrCap - 1)
        len = kCrashIrCap - 1;
    std::memcpy(t.ir, ir, len);
    t.ir[len] = '\0';
    t.ir_len = len;
}

void crash_diag_report(int fd)
{
    crash_diag_report_fd(fd, 0, 0, 0, nullptr, true);
}

} // namespace xlt

extern "C" void xlt_crash_diag_install(void)
{
    xlt::crash_diag_install_once();
}

extern "C" void xlt_crash_diag_set_thread_role(const char *role)
{
    xlt::crash_diag_set_thread_role(role);
}
