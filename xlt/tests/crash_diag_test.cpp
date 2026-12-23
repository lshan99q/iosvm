// SPDX-License-Identifier: MIT
/*
 * crash_diag_test.cpp — M1.32bs: host crash self-diagnosis (XLT_CRASH_DIAG).
 *
 * Every case runs in a forked child whose stderr is captured through a pipe, so the parent
 * can assert on the report text and on the child's termination signal:
 *  - SIGSEGV with XLT_CRASH_DIAG=1: report has signal/si_addr/si_code, host registers,
 *    guest block ring (64 entries, newest last), current block IR, backtrace, role/engine;
 *  - SIGABRT, SIGILL and SIGBUS also produce a report;
 *  - with the knob unset (or "0") install_once() is a no-op and nothing is printed;
 *  - install_once() is idempotent: a second call does not stack handlers.
 */
#include "crash_diag.h"

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                                          \
    } while (0)

bool contains(const std::string &hay, const std::string &needle)
{
    return hay.find(needle) != std::string::npos;
}

unsigned count_of(const std::string &hay, const std::string &needle)
{
    unsigned n = 0;
    std::size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        n++;
        pos += needle.size();
    }
    return n;
}

struct ChildRun {
    int status = 0;
    std::string out;
};

ChildRun run_child(void (*fn)(), const char *diag_env, const char *role)
{
    int fds[2];
    ChildRun res;
    if (pipe(fds) != 0) {
        CHECK(false);
        return res;
    }
    std::fflush(nullptr);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* Child: stderr -> pipe, no core files, then run the crashing body. */
        close(fds[0]);
        dup2(fds[1], 2);
        close(fds[1]);
        struct rlimit rl;
        rl.rlim_cur = 0;
        rl.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &rl);
        if (diag_env != nullptr)
            setenv("XLT_CRASH_DIAG", diag_env, 1);
        else
            unsetenv("XLT_CRASH_DIAG");
        if (role != nullptr)
            xlt::crash_diag_set_thread_role(role);
        fn();
        _exit(0);
    }
    close(fds[1]);
    char buf[4096];
    for (;;) {
        const ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n <= 0)
            break;
        res.out.append(buf, static_cast<std::size_t>(n));
    }
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    res.status = status;
    return res;
}

void child_segv()
{
    xlt::crash_diag_install_once();
    xlt::crash_diag_set_thread_engine(2, 4);
    /* 70 fills wrap the 64-entry ring; the two named blocks must be the last entries. */
    for (unsigned i = 0; i < 70; i++)
        xlt::crash_diag_note_block(0x3000ULL + i, 0xd503201fU);
    xlt::crash_diag_note_block(0x1000ULL, 0xd503201fU);
    xlt::crash_diag_note_block(0x2000ULL, 0xaa0003e1U);
    static const char ir[] = "define i32 @g() {\nentry:\n  ret i32 7\n}\n";
    xlt::crash_diag_set_current_ir(0x2000ULL, ir, sizeof(ir) - 1);
    volatile int *p = nullptr;
    *p = 1;
    _exit(0);
}

void child_abort()
{
    xlt::crash_diag_install_once();
    xlt::crash_diag_set_thread_engine(1, 2);
    std::abort();
}

volatile int g_raise_sig = 0;

void child_raise()
{
    xlt::crash_diag_install_once();
    xlt::crash_diag_set_thread_engine(0, 1);
    raise(g_raise_sig);
    _exit(0);
}

void child_segv_without_install()
{
    /* XLT_CRASH_DIAG unset/"0": install_once() must leave the default disposition alone. */
    xlt::crash_diag_install_once();
    volatile int *p = nullptr;
    *p = 1;
    _exit(0);
}

void child_segv_twice_install()
{
    xlt::crash_diag_install_once();
    xlt::crash_diag_install_once();
    xlt::crash_diag_set_thread_role("twice-role");
    xlt::crash_diag_set_thread_engine(3, 3);
    volatile int *p = nullptr;
    *p = 1;
    _exit(0);
}

} // namespace

int main()
{
    /* 1. SIGSEGV with XLT_CRASH_DIAG=1: full report. */
    {
        ChildRun r = run_child(child_segv, "1", "test-role");
        CHECK(WIFSIGNALED(r.status) && WTERMSIG(r.status) == SIGSEGV);
        CHECK(contains(r.out, "xlt: CRASH-DIAG signal=SIGSEGV(11) si_code=SEGV_MAPERR(1)"));
        CHECK(contains(r.out, "si_addr=0x0000000000000000"));
        CHECK(contains(r.out, "role=test-role engine=2/4"));
        CHECK(contains(r.out, "thread tid="));
        CHECK(contains(r.out, "host registers:"));
        CHECK(contains(r.out, "guest_pc=0x0000000000002000"));
        CHECK(contains(r.out, "recent_guest_blocks=64"));
        CHECK(contains(r.out, "guest pc=0x0000000000003008 w=0xd503201f"));
        CHECK(!contains(r.out, "guest pc=0x0000000000003000 w="));
        CHECK(contains(r.out, "guest pc=0x0000000000001000 w=0xd503201f"));
        CHECK(contains(r.out, "guest pc=0x0000000000002000 w=0xaa0003e1"));
        CHECK(contains(r.out, "current_block_ir pc=0x0000000000002000"));
        CHECK(contains(r.out, "define i32 @g() {"));
        CHECK(contains(r.out, "host backtrace:"));
        CHECK(contains(r.out, "xlt: CRASH-DIAG ================ end crash ================"));
        CHECK(count_of(r.out, "host crash") == 1);
    }

    /* 2. SIGABRT (abort()) is reported too. */
    {
        ChildRun r = run_child(child_abort, "1", "abrt-role");
        CHECK(WIFSIGNALED(r.status) && WTERMSIG(r.status) == SIGABRT);
        CHECK(contains(r.out, "signal=SIGABRT(6)"));
        CHECK(contains(r.out, "role=abrt-role engine=1/2"));
        CHECK(contains(r.out, "host registers:"));
    }

    /* 3. SIGILL and SIGBUS via raise(). */
    {
        g_raise_sig = SIGILL;
        ChildRun r = run_child(child_raise, "1", "ill-role");
        CHECK(WIFSIGNALED(r.status) && WTERMSIG(r.status) == SIGILL);
        CHECK(contains(r.out, "signal=SIGILL(4)"));
        CHECK(contains(r.out, "role=ill-role engine=0/1"));
    }
    {
        g_raise_sig = SIGBUS;
        ChildRun r = run_child(child_raise, "1", "bus-role");
        CHECK(WIFSIGNALED(r.status) && WTERMSIG(r.status) == SIGBUS);
        CHECK(contains(r.out, "signal=SIGBUS(7)"));
    }

    /* 4. Default off: no handler, no report, default termination. */
    {
        ChildRun r = run_child(child_segv_without_install, nullptr, "off-role");
        CHECK(WIFSIGNALED(r.status) && WTERMSIG(r.status) == SIGSEGV);
        CHECK(!contains(r.out, "CRASH-DIAG"));
    }
    {
        ChildRun r = run_child(child_segv_without_install, "0", "off0-role");
        CHECK(WIFSIGNALED(r.status) && WTERMSIG(r.status) == SIGSEGV);
        CHECK(!contains(r.out, "CRASH-DIAG"));
    }

    /* 5. install_once() is idempotent: one report, no recursive handler. */
    {
        ChildRun r = run_child(child_segv_twice_install, "1", nullptr);
        CHECK(WIFSIGNALED(r.status) && WTERMSIG(r.status) == SIGSEGV);
        CHECK(contains(r.out, "role=twice-role engine=3/3"));
        CHECK(count_of(r.out, "host crash") == 1);
    }

    std::printf("crash_diag_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
