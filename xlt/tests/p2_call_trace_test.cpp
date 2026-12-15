/* M1.27: XLT_CALL_TRACE — a bl/blr/blraa inside the debug window prints one XLTC line with
 * the callee's result when execution reaches the return address.
 *
 * The window may be a runtime VA range or a kernelcache link/file range (the same
 * conversion as XLT_FORCE_RET_PC).  The link form sits at 0x7004000..0x10000000, which used
 * to be classified as *file offsets*, so every link window missed (0 XLTC lines in the real
 * VM).  These cases pin:
 *   - interpreter and JIT full-VA windows,
 *   - link-form window and file-offset window (with the exact kernel anchor),
 *   - a window that starts in the middle of a block (the arm hook must still fire),
 *   - indirect blr and authenticated blraa,
 *   - nested traced calls (the inner return prints first, the outer one is still pending),
 *   - a warm disk cache: blocks translated without the knob must not be reused when it is
 *     set (they carry no hooks).
 *
 * Every case runs in a forked child so environment-variable and static-gate state cannot
 * leak between cases. */
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <vector>

#include "libxlt.h"
#include "p2.h"

using namespace xlt;

namespace {
constexpr uint64_t kBase = 0xfffffe0010000000ull;
constexpr uint64_t kCode = kBase + 0x1000;

struct Host {
    std::vector<uint8_t> ram = std::vector<uint8_t>(1 << 20, 0);
    HostOps ops() {
        HostOps h{};
        h.ram = ram.data();
        h.ram_base = kBase;
        h.ram_size = ram.size();
        return h;
    }
    void put(uint64_t va, uint32_t w) {
        const uint64_t idx = va - kBase;
        for (unsigned i = 0; i < 4; ++i) ram[idx + i] = static_cast<uint8_t>(w >> (8 * i));
    }
};

bool contains(const char *path, const char *needle) {
    FILE *f = std::fopen(path, "r");
    if (f == nullptr) return false;
    std::string s;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    std::fclose(f);
    return s.find(needle) != std::string::npos;
}

/* The standard payload: entry pattern, one traced call, callee returns 7, hvc stops. */
void put_common(Host &host) {
    host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4: kernel-entry pattern */
    host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
    host.put(kCode + 0x08, 0x9400000e); /* bl kCode + 0x40 */
    host.put(kCode + 0x0c, 0xd503201f); /* nop: the return address */
    host.put(kCode + 0x10, 0x14000000); /* b .: spin here after the traced call */
    host.put(kCode + 0x40, 0xd28000e0); /* mov x0, #7 */
    host.put(kCode + 0x44, 0xd65f03c0); /* ret */
    host.put(kCode + 0x48, 0xd4000002); /* hvc #0: end of the slice */
}

/* Interpreter: run the payload with the given anchor and window. */
void run_interp(Host &host, uint64_t entry, const char *window, uint64_t want_x0 = 7) {
    setenv("XLT_CALL_TRACE", window, 1);
    HostOps h = host.ops();
    h.kernel_entry_pc = entry;
    CpuRegs regs{};
    regs.pc = kCode;
    P2Engine engine(&h, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t steps = 0;
    (void)engine.run(16, &steps, &err);
    if (regs.x[0] != want_x0) {
        std::fprintf(stderr, "FAIL: callee result x0=%llu, expected %llu\n",
                     (unsigned long long)regs.x[0], (unsigned long long)want_x0);
        return;
    }
}

/* JIT: same payload through LibXlt with the block cache threshold at 1. */
void run_jit(Host &host, uint64_t entry, const char *window) {
    setenv("XLT_CALL_TRACE", window, 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    if (std::getenv("XLT_CALL_TRACE_DBG_TEST") != nullptr) setenv("XLT_CALL_TRACE_DBG", "1", 1);
    HostOps h = host.ops();
    h.kernel_entry_pc = entry;
    CpuRegs regs{};
    regs.pc = kCode;
    LibXlt lib(h);
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "FAIL: LibXlt init: %s\n", err.c_str());
        return;
    }
    Stats stats{};
    (void)lib.run(&regs, 64, false, &stats, &err);
}

/* --- cases ------------------------------------------------------------------------------ */

void case_interp_full_va() {
    Host host;
    put_common(host);
    run_interp(host, kCode, "0xfffffe0010001000:0xfffffe0010001100", 7);
}

void case_jit_full_va() {
    Host host;
    put_common(host);
    run_jit(host, kCode, "0xfffffe0010001000:0xfffffe0010001100");
}

/* Window given in kernelcache *link* form: anchor is the entry, so link L maps to
 * runtime = anchor + L - 0x951c000.  A hit needs L = 0x951c000 + (pc - anchor). */
void case_interp_link_window() {
    Host host;
    put_common(host);
    run_interp(host, kCode, "0x951c008:0x951c040");
}

void case_jit_link_window() {
    Host host;
    put_common(host);
    run_jit(host, kCode, "0x951c008:0x951c040");
}

/* Window given in kernelcache *file offset* form (runtime = anchor + off - 0x2518000). */
void case_interp_file_window() {
    Host host;
    put_common(host);
    run_interp(host, kCode, "0x2518008:0x2518040");
}

/* The window starts in the middle of the first block: the block entry is outside it, but
 * the bl inside it must still arm (JIT hooks check the runtime pc, not the block entry). */
void case_jit_mid_block_window() {
    Host host;
    host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4 */
    host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
    host.put(kCode + 0x08, 0x9400000e); /* bl kCode + 0x40 */
    host.put(kCode + 0x0c, 0xd503201f); /* nop */
    host.put(kCode + 0x10, 0x14000000); /* b . */
    host.put(kCode + 0x40, 0xd28000e0); /* mov x0, #7 */
    host.put(kCode + 0x44, 0xd65f03c0); /* ret */
    /* Window covers only the bl and its return, not the block entry (kCode). */
    run_jit(host, kCode, "0xfffffe0010001008:0xfffffe0010001010");
}

/* Indirect blr: the arm target is the register value. */
void case_jit_blr() {
    Host host;
    host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4 */
    host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
    host.put(kCode + 0x08, 0xd63f0120); /* blr x9 */
    host.put(kCode + 0x0c, 0xd503201f); /* nop */
    host.put(kCode + 0x10, 0x14000000); /* b . */
    host.put(kCode + 0x40, 0xd28000e0); /* mov x0, #7 */
    host.put(kCode + 0x44, 0xd65f03c0); /* ret */
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_CALL_TRACE", "0xfffffe0010001000:0xfffffe0010001100", 1);
    HostOps h = host.ops();
    h.kernel_entry_pc = kCode;
    CpuRegs regs{};
    regs.pc = kCode;
    regs.x[9] = kCode + 0x40;
    LibXlt lib(h);
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "FAIL: LibXlt init: %s\n", err.c_str());
        return;
    }
    Stats stats{};
    (void)lib.run(&regs, 8, false, &stats, &err);
    if (regs.x[0] != 7) {
        std::fprintf(stderr, "FAIL: blr callee result x0=%llu\n", (unsigned long long)regs.x[0]);
    }
}

/* Authenticated indirect call (blraa x9, x10): same arm path as blr with pac_auth set. */
void case_jit_blraa() {
    Host host;
    host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4 */
    host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
    host.put(kCode + 0x08, 0xd63f0920); /* blraa x9, x10 */
    host.put(kCode + 0x0c, 0xd503201f); /* nop */
    host.put(kCode + 0x10, 0x14000000); /* b . */
    host.put(kCode + 0x40, 0xd28000e0); /* mov x0, #7 */
    host.put(kCode + 0x44, 0xd65f03c0); /* ret */
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_CALL_TRACE", "0xfffffe0010001000:0xfffffe0010001100", 1);
    HostOps h = host.ops();
    h.kernel_entry_pc = kCode;
    CpuRegs regs{};
    regs.pc = kCode;
    regs.x[9] = kCode + 0x40;
    regs.x[10] = 0;
    LibXlt lib(h);
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "FAIL: LibXlt init: %s\n", err.c_str());
        return;
    }
    Stats stats{};
    (void)lib.run(&regs, 8, false, &stats, &err);
    if (regs.x[0] != 7) {
        std::fprintf(stderr, "FAIL: blraa callee result x0=%llu\n",
                     (unsigned long long)regs.x[0]);
    }
}

/* Nested traced calls: outer bl at +0x08 calls A (+0x40); A's bl at +0x44 calls B (+0x80).
 * B returns 9, A returns the same value.  Both returns must print, inner first. */
void case_jit_nested_calls() {
    Host host;
    host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4 */
    host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
    host.put(kCode + 0x08, 0x9400000e); /* bl +0x40 (A) */
    host.put(kCode + 0x0c, 0xd503201f); /* nop */
    host.put(kCode + 0x10, 0x14000000); /* b . */
    /* A saves its own link register before the inner call (a plain bl would clobber x30 and
     * the return would loop on itself). */
    host.put(kCode + 0x40, 0xaa1e03f3); /* mov x19, x30 */
    host.put(kCode + 0x44, 0x9400000f); /* bl +0x80 (B) */
    host.put(kCode + 0x48, 0xaa1303fe); /* mov x30, x19 */
    host.put(kCode + 0x4c, 0xd65f03c0); /* ret */
    host.put(kCode + 0x80, 0xd2800120); /* mov x0, #9 */
    host.put(kCode + 0x84, 0xd65f03c0); /* ret */
    run_jit(host, kCode, "0xfffffe0010001000:0xfffffe0010001100");
}

/* Same nested payload through the interpreter (checks the pending stack without the JIT). */
void case_interp_nested_calls() {
    Host host;
    host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4 */
    host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
    host.put(kCode + 0x08, 0x9400000e); /* bl +0x40 (A) */
    host.put(kCode + 0x0c, 0xd503201f); /* nop */
    host.put(kCode + 0x10, 0x14000000); /* b . */
    host.put(kCode + 0x40, 0xaa1e03f3); /* mov x19, x30 */
    host.put(kCode + 0x44, 0x9400000f); /* bl +0x80 (B) */
    host.put(kCode + 0x48, 0xaa1303fe); /* mov x30, x19 */
    host.put(kCode + 0x4c, 0xd65f03c0); /* ret */
    host.put(kCode + 0x80, 0xd2800120); /* mov x0, #9 */
    host.put(kCode + 0x84, 0xd65f03c0); /* ret */
    run_interp(host, kCode, "0xfffffe0010001000:0xfffffe0010001100", 9);
}

/* Warm disk cache: the first run populates it *without* the knob (no hooks in the objects),
 * the second run enables XLT_CALL_TRACE on the same cache dir.  Reusing the cached objects
 * would print nothing, so the knob must bypass the disk cache. */
void cold_cache_child() {
    Host host;
    put_common(host);
    unsetenv("XLT_CALL_TRACE");
    HostOps h = host.ops();
    h.kernel_entry_pc = kCode;
    CpuRegs regs{};
    regs.pc = kCode;
    LibXlt lib(h);
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "FAIL: cold LibXlt init: %s\n", err.c_str());
        _exit(1);
    }
    Stats stats{};
    (void)lib.run(&regs, 16, false, &stats, &err);
    /* Return (not _exit) so ~LibXlt flushes the disk cache; the caller exits. */
}

void case_warm_cache() {
    const std::string dir = "/tmp/xlt-call-trace-cache";
    char cmd[512];
    std::snprintf(cmd, sizeof cmd, "rm -rf %s", dir.c_str());
    if (std::system(cmd) != 0) { /* best effort */ }
    setenv("XLT_CACHE_DIR", dir.c_str(), 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    /* The cold run must be a separate process: call_trace_on() caches the environment at
     * its first call, and it is first called while the cold run executes. */
    std::fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        cold_cache_child();
        _exit(1);
    }
    int st = 0;
    (void)waitpid(pid, &st, 0);
    Host host;
    put_common(host);
    /* warm run: call trace on, same cache dir */
    run_jit(host, kCode, "0xfffffe0010001000:0xfffffe0010001100");
}

using CaseFn = void (*)();

struct Case {
    const char *name;
    CaseFn fn;
    const char *expect_a;
    const char *expect_b;
};

int run_child(const Case &c, const char *log) {
    std::fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int saved = dup(fileno(stderr));
        int fd = open(log, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd >= 0) dup2(fd, fileno(stderr));
        c.fn();
        std::fflush(stderr);
        if (fd >= 0) {
            dup2(saved, fileno(stderr));
            close(saved);
            close(fd);
        }
        _exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
} // namespace

int main() {
    const Case cases[] = {
        {"interp_full", case_interp_full_va,
         "XLTC pc=0xfffffe0010001008 tgt=0xfffffe0010001040 ret=0xfffffe001000100c", "x0=0x7"},
        {"jit_full", case_jit_full_va, "XLTC pc=0xfffffe0010001008", "x0=0x7"},
        {"interp_link", case_interp_link_window,
         "XLTC pc=0xfffffe0010001008 tgt=0xfffffe0010001040", "x0=0x7"},
        {"jit_link", case_jit_link_window, "XLTC pc=0xfffffe0010001008", "x0=0x7"},
        {"interp_file", case_interp_file_window, "XLTC pc=0xfffffe0010001008", "x0=0x7"},
        {"jit_mid_block", case_jit_mid_block_window,
         "XLTC pc=0xfffffe0010001008 tgt=0xfffffe0010001040", "x0=0x7"},
        {"jit_blr", case_jit_blr, "XLTC pc=0xfffffe0010001008", "x0=0x7"},
        {"jit_blraa", case_jit_blraa, "XLTC pc=0xfffffe0010001008", "x0=0x7"},
        {"interp_nested", case_interp_nested_calls,
         "XLTC pc=0xfffffe0010001044 tgt=0xfffffe0010001080", "XLTC pc=0xfffffe0010001008"},
        {"jit_nested", case_jit_nested_calls,
         "XLTC pc=0xfffffe0010001044 tgt=0xfffffe0010001080", "XLTC pc=0xfffffe0010001008"},
        {"warm_cache", case_warm_cache, "XLTC pc=0xfffffe0010001008", "x0=0x7"},
    };
    int failures = 0;
    for (const Case &c : cases) {
        char log[256];
        std::snprintf(log, sizeof log, "/tmp/xlt-call-trace-%s.stderr", c.name);
        int rc = run_child(c, log);
        if (rc != 0) {
            std::printf("FAIL: %s child exit %d (see %s)\n", c.name, rc, log);
            ++failures;
            continue;
        }
        if (!contains(log, c.expect_a)) {
            std::printf("FAIL: %s missing '%s' (see %s)\n", c.name, c.expect_a, log);
            ++failures;
            continue;
        }
        if (c.expect_b != nullptr && !contains(log, c.expect_b)) {
            std::printf("FAIL: %s missing '%s' (see %s)\n", c.name, c.expect_b, log);
            ++failures;
            continue;
        }
        if (contains(log, "FAIL:")) {
            std::printf("FAIL: %s logged an inner failure (see %s)\n", c.name, log);
            ++failures;
            continue;
        }
        if (std::strcmp(c.name, "jit_nested") == 0) {
            /* Inner (B) return must print before the outer (A) return. */
            FILE *f = std::fopen(log, "r");
            std::string s;
            char buf[4096];
            size_t n;
            while (f != nullptr && (n = std::fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
            if (f != nullptr) std::fclose(f);
            const size_t inner = s.find("XLTC pc=0xfffffe0010001044");
            const size_t outer = s.find("XLTC pc=0xfffffe0010001008");
            if (inner == std::string::npos || outer == std::string::npos || inner > outer) {
                std::printf("FAIL: nested returns out of order (see %s)\n", log);
                ++failures;
            }
        }
    }
    if (failures == 0) std::printf("p2_call_trace_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
