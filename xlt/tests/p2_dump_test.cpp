/* M1.27: XLT_DUMP_AT_PC — dump pc normalization (link/file -> runtime, same as
 * XLT_FORCE_RET_PC) and register-indirect XLT_DUMP_VA ([xN]+off / [sp+off]).
 * The guest runs the kernel-entry pattern (mov x8,#4; cmp x8,x8) so the engine learns its
 * kernel anchor, branches to a block containing the dump pc, and the dump must read the
 * 16-byte tag x1 points at — in the interpreter and on the JIT batch path. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

#include "libxlt.h"
#include "p2.h"

using namespace xlt;

namespace {
constexpr uint64_t kBase = 0xfffffe0010000000ull;
constexpr uint64_t kCode = kBase + 0x1000;
constexpr uint64_t kTag = kBase + 0x8000;
constexpr uint64_t kEntryLink = 0x951c000ull;

struct Host {
    std::vector<uint8_t> ram = std::vector<uint8_t>(1 << 20, 0);
    HostOps ops() {
        HostOps h{};
        h.ram = ram.data();
        h.ram_base = kBase;
        h.ram_size = ram.size();
        /* The synthetic kernel starts at kCode: hand the engine the entry explicitly (the
         * accelerator does the same with the image's LC_UNIXTHREAD) so the tests do not
         * depend on the in-guest entry signature. */
        h.kernel_entry_pc = kCode;
        return h;
    }
    void put(uint64_t va, uint32_t w) {
        const uint64_t idx = va - kBase;
        for (unsigned i = 0; i < 4; ++i) ram[idx + i] = static_cast<uint8_t>(w >> (8 * i));
    }
};

std::string read_file(const char *path) {
    FILE *f = std::fopen(path, "r");
    if (f == nullptr) return {};
    std::string s;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    std::fclose(f);
    return s;
}
} // namespace

int main() {
    const std::string err_path = "/tmp/xlt-dump-test.stderr";
    setenv("XLT_TRACE_ANCHOR", "1", 1);
    std::fflush(stderr);
    const int saved = dup(2);
    const int fd = open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(fd, 2);
    close(fd);

    int failures = 0;
    for (int path = 0; path < 2; ++path) {
        Host host;
        host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4: kernel entry pattern */
        host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
        host.put(kCode + 0x08, 0x14000002); /* b kCode + 0x10 */
        host.put(kCode + 0x0c, 0xd503201f); /* nop */
        host.put(kCode + 0x10, 0xd503201f); /* nop: the dump pc (a block entry) */
        host.put(kCode + 0x14, 0xd503201f);
        host.put(kCode + 0x18, 0x14000000); /* b . */
        for (unsigned i = 0; i < 16; ++i) host.ram[kTag - kBase + i] = static_cast<uint8_t>(0xa0 + i);

        /* file offset whose runtime VA is kCode + 0x10: runtime = anchor + file - 0x2518000. */
        const uint64_t dump_file = (kCode + 0x10) - kCode + 0x2518000ull;
        setenv("XLT_DUMP_AT_PC", std::to_string(dump_file).c_str(), 1);
        setenv("XLT_DUMP_PTR", "x1", 1);
        setenv("XLT_DUMP_LEN", "16", 1);

        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.x[1] = kTag;
        regs.sp = kBase + 0x4000;
        std::string err;
        if (path == 0) {
            HostOps h = host.ops();
            P2Engine eng(&h, &regs);
            for (int i = 0; i < 40 && regs.halted == 0; ++i) {
                if (eng.step_one(&err) != 0) {
                    break;
                }
            }
        } else {
            HostOps h = host.ops();
            LibXlt lib(h);            Stats stats{};
            (void)lib.run(&regs, 2000, false, &stats, &err);
        }
        std::fflush(stderr);
        if (host.ops().kernel_entry_pc == 0) {
            std::fprintf(stderr, "FAIL: test host lost kernel_entry_pc\n");
            ++failures;
        }
        const std::string out = read_file(err_path.c_str());
        const char *name = path == 0 ? "interp" : "jit";
        const std::string want = "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf";
        if (out.find("XLTD") == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s no XLTD\n", name);
            ++failures;
        } else if (out.find(want) == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s bytes missing:\n%s\n", name, out.c_str());
            ++failures;
        }
    }
    /* XLT_STOP_DUMP_PC (force-ret stop entry): the XLTD bytes must come from a VA -> PA
     * walk of the pointer's VA, not a PA read of that number. */
    {
        Host host;
        host.put(kCode + 0x00, 0xd503201f);
        host.put(kCode + 0x04, 0xd503201f);
        host.put(kCode + 0x08, 0x14000000);
        for (unsigned i = 0; i < 16; ++i)
            host.ram[kTag - kBase + i] = static_cast<uint8_t>(0x50 + i);
        setenv("XLT_STOP_DUMP_PC", std::to_string(kCode + 0x04).c_str(), 1);
        setenv("XLT_DUMP_PTR", "x1", 1);
        setenv("XLT_DUMP_LEN", "16", 1);
        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.x[1] = kTag;
        regs.sp = kBase + 0x4000;
        std::string err;
        HostOps h = host.ops();
        P2Engine eng(&h, &regs);
        for (int i = 0; i < 8 && regs.halted == 0; ++i) {
            if (eng.step_one(&err) != 0) {
                break;
            }
        }
        unsetenv("XLT_STOP_DUMP_PC");
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        if (out.find("XLTD pc=fffffe0010001004 stop=1") == std::string::npos ||
            out.find("XLTD pc=fffffe0010001004 reg=x1 val=fffffe0010008000 "
                     "bytes=505152535455565758595a5b5c5d5e5f") == std::string::npos ||
            regs.halted == 0) {
            std::fprintf(stderr, "FAIL: stop-dump VA bytes:\n%s\n", out.c_str());
            ++failures;
        }
    }
    /* XLT_STOP_DUMP_PC in the middle of a block: interpreter and JIT must both stop there
     * (the block is split at the stop pc, so the per-block force-ret check sees it). */
    for (int path = 0; path < 2; ++path) {
        Host host;
        host.put(kCode + 0x00, 0xd503201f);
        host.put(kCode + 0x04, 0xd503201f); /* the stop pc, mid-block */
        host.put(kCode + 0x08, 0xd503201f);
        host.put(kCode + 0x0c, 0x14000000); /* b . */
        for (unsigned i = 0; i < 16; ++i)
            host.ram[kTag - kBase + i] = static_cast<uint8_t>(0x60 + i);
        setenv("XLT_STOP_DUMP_PC", std::to_string(kCode + 0x04).c_str(), 1);
        setenv("XLT_DUMP_PTR", "x1", 1);
        setenv("XLT_DUMP_LEN", "16", 1);
        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.x[1] = kTag;
        regs.sp = kBase + 0x4000;
        std::string err;
        if (path == 0) {
            HostOps h = host.ops();
            P2Engine eng(&h, &regs);
            for (int i = 0; i < 8 && regs.halted == 0; ++i) {
                if (eng.step_one(&err) != 0) {
                    break;
                }
            }
        } else {
            HostOps h = host.ops();
            LibXlt lib(h);
            Stats stats{};
            (void)lib.run(&regs, 5000, false, &stats, &err);
        }
        unsetenv("XLT_STOP_DUMP_PC");
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        if (out.find("XLTD pc=fffffe0010001004 reg=x1 val=fffffe0010008000 "
                     "bytes=606162636465666768696a6b6c6d6e6f") == std::string::npos ||
            regs.halted == 0) {
            std::fprintf(stderr, "FAIL: %s mid-block stop-dump:\n%s\n",
                         path == 0 ? "interp" : "jit", out.c_str());
            ++failures;
        }
    }
    /* XLT_REGS_TRACE: one XR line per executed instruction in the window, interpreter and
     * JIT alike (the dispatcher routes the window through the interpreter). */
    for (int path = 0; path < 2; ++path) {
        Host host;
        host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4: kernel entry pattern */
        host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
        host.put(kCode + 0x08, 0xd28000e0); /* mov x0, #7 */
        host.put(kCode + 0x0c, 0x91000c01); /* add x1, x0, #3 */
        host.put(kCode + 0x10, 0x14000000); /* b . */
        static char rt_env[64];
        /* Mid-block window: the block starts at kCode, the window opens at kCode+8.  The
         * engine must split the region at the window bounds so the dispatcher sees them. */
        std::snprintf(rt_env, sizeof(rt_env), "0x%llx:0x%llx", (unsigned long long)(kCode + 8),
                      (unsigned long long)(kCode + 0x10));
        setenv("XLT_REGS_TRACE", rt_env, 1);
        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.sp = kBase + 0x4000;
        std::string err;
        if (path == 0) {
            HostOps h = host.ops();
            P2Engine eng(&h, &regs);
            for (int i = 0; i < 8 && regs.halted == 0; ++i) {
                if (eng.step_one(&err) != 0) {
                    break;
                }
            }
        } else {
            HostOps h = host.ops();
            LibXlt lib(h);
            Stats stats{};
            (void)lib.run(&regs, 5000, false, &stats, &err);
        }
        unsetenv("XLT_REGS_TRACE");
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        const char *name = path == 0 ? "interp" : "jit";
        const std::string p0 = "XR pc=fffffe0010001000";
        const std::string p8 = "XR pc=fffffe0010001008 insn=d28000e0";
        const std::string pc12 = "XR pc=fffffe001000100c insn=91000c01 x0=0000000000000007";
        if (out.find(p0) != std::string::npos) {
            std::fprintf(stderr, "FAIL: %s regs-trace printed outside the window:\n%s\n", name,
                         out.c_str());
            ++failures;
        }
        if (out.find(p8) == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s regs-trace mid-block first line missing:\n%s\n", name,
                         out.c_str());
            ++failures;
        }
        if (out.find(p8) == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s regs-trace mov line missing:\n%s\n", name, out.c_str());
            ++failures;
        }
        if (out.find(pc12) == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s regs-trace add line/x0 missing:\n%s\n", name, out.c_str());
            ++failures;
        }
    }

    /* XLT_STOP_DUMP_PC: force-ret style stop; every XLT_DUMP_PTR register is printed and
     * the run halts (interpreter and JIT alike). */
    for (int path = 0; path < 2; ++path) {
        Host host;
        host.put(kCode + 0x00, 0xd2800088);
        host.put(kCode + 0x04, 0xeb08001f);
        host.put(kCode + 0x08, 0x14000002);
        host.put(kCode + 0x0c, 0xd503201f);
        host.put(kCode + 0x10, 0xd503201f);
        host.put(kCode + 0x14, 0xd503201f);
        host.put(kCode + 0x18, 0x14000000);
        for (unsigned i = 0; i < 16; ++i) host.ram[kTag - kBase + i] = static_cast<uint8_t>(0xa0 + i);
        unsetenv("XLT_DUMP_AT_PC");
        setenv("XLT_STOP_DUMP_PC",
               std::to_string((kCode + 0x10) - kCode + 0x2518000ull).c_str(), 1);
        setenv("XLT_DUMP_PTR", "x0,x1", 1);
        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.x[0] = kTag - 8;
        regs.x[1] = kTag;
        regs.sp = kBase + 0x4000;
        std::string err;
        if (path == 0) {
            HostOps h = host.ops();
            P2Engine eng(&h, &regs);
            for (int i = 0; i < 40 && regs.halted == 0; ++i) {
                if (eng.step_one(&err) != 0) {
                    break;
                }
            }
        } else {
            HostOps h = host.ops();
            LibXlt lib(h);
            Stats stats{};
            (void)lib.run(&regs, 2000, false, &stats, &err);
        }
        unsetenv("XLT_STOP_DUMP_PC");
        unsetenv("XLT_DUMP_PTR");
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        const char *name = path == 0 ? "interp" : "jit";
        if (regs.halted != 1) {
            std::fprintf(stderr, "FAIL: %s stop-dump did not halt\n", name);
            ++failures;
        }
        if (out.find("XLTD pc=fffffe0010001010 reg=x0") == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s stop-dump x0 line missing:\n%s\n", name, out.c_str());
            ++failures;
        }
        if (out.find("reg=x1 val=fffffe0010008000 bytes=a0a1a2a3a4a5a6a7a8a9aaabacadaeaf") ==
            std::string::npos) {
            std::fprintf(stderr, "FAIL: %s stop-dump x1 bytes missing:\n%s\n", name, out.c_str());
            ++failures;
        }
    }
    /* A two-word lookalike before the real entry must not seed the anchor: the fallback
     * requires XNU's full four-word entry signature. */
    {
        Host host;
        host.put(kCode + 0x00, 0xd2800088); /* decoy: same first two words */
        host.put(kCode + 0x04, 0xeb08001f);
        host.put(kCode + 0x08, 0x14000004); /* b kCode + 0x18 */
        host.put(kCode + 0x0c, 0xd503201f);
        host.put(kCode + 0x14, 0xd503201f);
        host.put(kCode + 0x18, 0xd2800088); /* the real entry */
        host.put(kCode + 0x1c, 0xeb08001f);
        host.put(kCode + 0x20, 0x540000c1);
        host.put(kCode + 0x24, 0xf0000ea8);
        host.put(kCode + 0x28, 0xd503201f);
        host.put(kCode + 0x2c, 0x14000000); /* b . */
        HostOps h = host.ops();
        h.kernel_entry_pc = 0; /* exercise the in-guest fallback */
        std::fflush(stderr);
        (void)std::freopen(err_path.c_str(), "w", stderr); /* fresh window for this case */
        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.sp = kBase + 0x4000;
        std::string err;
        P2Engine eng(&h, &regs);
        for (int i = 0; i < 20 && regs.halted == 0; ++i) {
            if (eng.step_one(&err) != 0) {
                break;
            }
        }
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        static char want_anchor[64];
        std::snprintf(want_anchor, sizeof(want_anchor), "TRACE-ANCHOR pc=%llx",
                      (unsigned long long)(kCode + 0x18));
        static char decoy_anchor[64];
        std::snprintf(decoy_anchor, sizeof(decoy_anchor), "TRACE-ANCHOR pc=%llx",
                      (unsigned long long)kCode);
        if (eng.kernel_anchor() != kCode + 0x18) {
            std::fprintf(stderr, "FAIL: kernel_anchor getter=%llx want %llx\n",
                         (unsigned long long)eng.kernel_anchor(),
                         (unsigned long long)(kCode + 0x18));
            ++failures;
        }
        if (out.find(want_anchor) == std::string::npos) {
            std::fprintf(stderr, "FAIL: entry anchor not at the real entry\n");
            ++failures;
        }
        if (out.find(decoy_anchor) != std::string::npos) {
            std::fprintf(stderr, "FAIL: anchor seeded at the two-word lookalike\n");
            ++failures;
        }
    }

    /* M1.29: XLT_REGS_TRACE_V=1 appends q0..q31 to the XR line; with the knob unset the
     * line keeps its old shape (no " q" field). */
    for (int pass = 0; pass < 2; ++pass) {
        for (int path = 0; path < 2; ++path) {
            const std::string before = read_file(err_path.c_str());
            Host host;
            host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4: kernel entry pattern */
            host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
            host.put(kCode + 0x08, 0x52800841); /* mov w1, #0x42 */
            host.put(kCode + 0x0c, 0x4e010c20); /* dup v0.16b, w1 */
            host.put(kCode + 0x10, 0xd28000e0); /* mov x0, #7 */
            host.put(kCode + 0x14, 0x14000000); /* b . */
            static char rt_env[64];
            std::snprintf(rt_env, sizeof(rt_env), "0x%llx:0x%llx",
                          (unsigned long long)kCode,
                          (unsigned long long)(kCode + 0x14));
            setenv("XLT_REGS_TRACE", rt_env, 1);
            if (pass == 1) setenv("XLT_REGS_TRACE_V", "1", 1);
            else unsetenv("XLT_REGS_TRACE_V");
            std::fflush(stderr);
            CpuRegs regs{};
            regs.pc = kCode;
            regs.sp = kBase + 0x4000;
            std::string err;
            if (path == 0) {
                HostOps h = host.ops();
                P2Engine eng(&h, &regs);
                for (int i = 0; i < 8 && regs.halted == 0; ++i) {
                    if (eng.step_one(&err) != 0) break;
                }
            } else {
                HostOps h = host.ops();
                LibXlt lib(h);
                Stats stats{};
                (void)lib.run(&regs, 5000, false, &stats, &err);
            }
            unsetenv("XLT_REGS_TRACE");
            unsetenv("XLT_REGS_TRACE_V");
            std::fflush(stderr);
            const std::string all = read_file(err_path.c_str());
            const std::string out = all.substr(before.size());
            const char *name = path == 0 ? "interp" : "jit";
            /* the mov x0 line is printed *before* executing mov x0: v0 is already dup'ed. */
            const std::string x0line = "XR pc=fffffe0010001010 insn=d28000e0";
            if (out.find(x0line) == std::string::npos) {
                std::fprintf(stderr, "FAIL: %s V=%d XR line missing:\n%s\n", name, pass,
                             out.c_str());
                ++failures;
                continue;
            }
            if (pass == 0) {
                if (out.find(" q0=") != std::string::npos) {
                    std::fprintf(stderr, "FAIL: %s V unset but q0 printed:\n%s\n", name,
                                 out.c_str());
                    ++failures;
                }
            } else {
                const std::string q0 = " q0=42424242424242424242424242424242";
                const std::string q0_hi = " q0=0";
                if (out.find(q0) == std::string::npos) {
                    std::fprintf(stderr, "FAIL: %s V=1 q0 missing/wrong:\n%s\n", name,
                                 out.c_str());
                    ++failures;
                }
                if (out.find(" q31=") == std::string::npos) {
                    std::fprintf(stderr, "FAIL: %s V=1 q31 missing:\n%s\n", name,
                                 out.c_str());
                    ++failures;
                }
                (void)q0_hi;
                /* original fields keep their order: nzcv comes before the q fields. */
                const size_t nz = out.find(x0line);
                const size_t qpos = out.find(" q0=", nz);
                if (qpos != std::string::npos && out.find(" nzcv=", nz) > qpos) {
                    std::fprintf(stderr, "FAIL: %s V=1 q field before nzcv:\n%s\n", name,
                                 out.c_str());
                    ++failures;
                }
            }
        }
    }

    /* M1.29: XLT_STORE_TRACE=<va_lo>:<va_hi> prints one XS line per store in the window,
     * for str/strb/strh (interpreter and JIT); windows go through force_ret_va(), so the
     * link-VA form works too.  No XS lines when the knob is unset. */
    for (int form = 0; form < 3; ++form) { /* 0: off, 1: runtime VA, 2: link VA */
        for (int path = 0; path < 2; ++path) {
            const std::string before = read_file(err_path.c_str());
            Host host;
            host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4 */
            host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
            host.put(kCode + 0x08, 0xd2802462); /* mov x2, #0x123 */
            host.put(kCode + 0x0c, 0xf9000022); /* str x2, [x1] */
            host.put(kCode + 0x10, 0x39002022); /* strb w2, [x1, #8] */
            host.put(kCode + 0x14, 0x79002022); /* strh w2, [x1, #16] */
            host.put(kCode + 0x18, 0x14000000); /* b . */
            static char st_env[96];
            if (form == 0) {
                unsetenv("XLT_STORE_TRACE");
            } else if (form == 1) {
                std::snprintf(st_env, sizeof(st_env), "0x%llx:0x%llx",
                              (unsigned long long)(kBase + 0x6000),
                              (unsigned long long)(kBase + 0x7000));
                setenv("XLT_STORE_TRACE", st_env, 1);
            } else {
                const uint64_t lo_link = 0x951c000ull + 0x5000; /* runtime kBase+0x6000 */
                const uint64_t hi_link = 0x951c000ull + 0x6000;
                std::snprintf(st_env, sizeof(st_env), "0x%llx:0x%llx",
                              (unsigned long long)lo_link, (unsigned long long)hi_link);
                setenv("XLT_STORE_TRACE", st_env, 1);
            }
            setenv("XLT_STORE_TRACE_MAX", "1000", 1);
            std::fflush(stderr);
            CpuRegs regs{};
            regs.pc = kCode;
            regs.x[1] = kBase + 0x6000;
            regs.sp = kBase + 0x4000;
            std::string err;
            if (path == 0) {
                HostOps h = host.ops();
                P2Engine eng(&h, &regs);
                for (int i = 0; i < 16 && regs.halted == 0; ++i) {
                    if (eng.step_one(&err) != 0) break;
                }
            } else {
                HostOps h = host.ops();
                LibXlt lib(h);
                Stats stats{};
                (void)lib.run(&regs, 5000, false, &stats, &err);
            }
            unsetenv("XLT_STORE_TRACE");
            unsetenv("XLT_STORE_TRACE_MAX");
            std::fflush(stderr);
            const std::string all = read_file(err_path.c_str());
            const std::string out = all.substr(before.size());
            const char *name = path == 0 ? "interp" : "jit";
            if (form == 0) {
                if (out.find("XS " + std::string("pc=")) != std::string::npos) {
                    std::fprintf(stderr, "FAIL: %s store-trace printed while off:\n%s\n", name,
                                 out.c_str());
                    ++failures;
                }
                continue;
            }
            const std::string s8 = "XS pc=fffffe001000100c addr=fffffe0010006000 size=8 val=0000000000000123";
            const std::string s1 = "XS pc=fffffe0010001010 addr=fffffe0010006008 size=1 val=23";
            const std::string s2 = "XS pc=fffffe0010001014 addr=fffffe0010006010 size=2 val=0123";
            if (out.find(s8) == std::string::npos || out.find(s1) == std::string::npos ||
                out.find(s2) == std::string::npos) {
                std::fprintf(stderr, "FAIL: %s form=%d store-trace lines missing:\n%s\n", name,
                             form, out.c_str());
                ++failures;
            }
            if (host.ram[(kBase + 0x6000) - kBase] != 0x23 ||
                host.ram[(kBase + 0x6008) - kBase] != 0x23 ||
                host.ram[(kBase + 0x6010) - kBase] != 0x23) {
                std::fprintf(stderr, "FAIL: %s form=%d store not performed\n", name, form);
                ++failures;
            }
        }
    }

    /* XLT_PRINT_VBAR: a kernel VA written to VBAR_EL1 derives the anchor exactly
     * (vbar = 0xfffffe0008ca7000 + slide), overriding any pattern-derived value. */
    {
        Host host;
        host.put(kCode + 0x00, 0xd518c000); /* msr vbar_el1, x0 */
        host.put(kCode + 0x04, 0xd503201f);
        host.put(kCode + 0x08, 0x14000000); /* b . */
        setenv("XLT_PRINT_VBAR", "1", 1);
        std::fflush(stderr);
        (void)std::freopen(err_path.c_str(), "w", stderr);
        std::fflush(stderr);
        HostOps h = host.ops();
        h.kernel_entry_pc = 0;
        CpuRegs regs{};
        regs.pc = kCode;
        regs.sp = kBase + 0x4000;
        regs.x[0] = 0xfffffe0036b5a000ull; /* slide 0x2deaf000 = vbar - 0x8cab000 */
        std::string err;
        P2Engine eng(&h, &regs);
        for (int i = 0; i < 4 && regs.halted == 0; ++i) {
            if (eng.step_one(&err) != 0) {
                break;
            }
        }
        unsetenv("XLT_PRINT_VBAR");
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        if (out.find("XVBAR vbar=fffffe0036b5a000 slide=000000002deaf000 "
                     "anchor=fffffe00373cb000") == std::string::npos) {
            std::fprintf(stderr, "FAIL: XVBAR line missing:\n%s\n", out.c_str());
            ++failures;
        }
        if (eng.kernel_anchor() != 0xfffffe00373cb000ull) {
            std::fprintf(stderr, "FAIL: vbar-derived anchor=%llx\n",
                         (unsigned long long)eng.kernel_anchor());
            ++failures;
        }
    }

    /* M1.30: XLT_DUMP_VA — arbitrary guest VA ranges through the VA->PA walker, sha256 +
     * 256-byte hexdump + raw file, at the stop-dump pc (interpreter and JIT) and at
     * XLT_DUMP_VA_AT expressed in kernelcache link space. */
    for (int path = 0; path < 2; ++path) {
        Host host;
        host.put(kCode + 0x00, 0xd2800088);
        host.put(kCode + 0x04, 0xeb08001f);
        host.put(kCode + 0x08, 0x14000002);
        host.put(kCode + 0x0c, 0xd503201f);
        host.put(kCode + 0x10, 0xd503201f);
        host.put(kCode + 0x14, 0xd503201f);
        host.put(kCode + 0x18, 0x14000000);
        for (unsigned i = 0; i < 32; ++i)
            host.ram[kTag - kBase + i] = static_cast<uint8_t>(0x30 + i);
        const std::string file = "/tmp/xlt-dump-va-test.bin";
        std::remove(file.c_str());
        unsetenv("XLT_DUMP_AT_PC");
        unsetenv("XLT_DUMP_PTR");
        setenv("XLT_STOP_DUMP_PC",
               std::to_string((kCode + 0x10) - kCode + 0x2518000ull).c_str(), 1);
        /* Two ranges: a mapped 32-byte tag (with file output) and an unmapped VA. */
        const std::string spec = std::to_string(kTag) + ":32:" + file + "," +
                                 std::to_string(kBase + (1ull << 20) + 0x1000) + ":16" +
                                 ",reg:x1:0:16";
        setenv("XLT_DUMP_VA", spec.c_str(), 1);
        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.sp = kBase + 0x4000;
        regs.x[1] = kTag;
        std::string err;
        if (path == 0) {
            HostOps h = host.ops();
            P2Engine eng(&h, &regs);
            for (int i = 0; i < 40 && regs.halted == 0; ++i) {
                if (eng.step_one(&err) != 0) {
                    break;
                }
            }
        } else {
            HostOps h = host.ops();
            LibXlt lib(h);
            Stats stats{};
            (void)lib.run(&regs, 2000, false, &stats, &err);
        }
        unsetenv("XLT_STOP_DUMP_PC");
        unsetenv("XLT_DUMP_VA");
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        const char *name = path == 0 ? "interp" : "jit";
        const std::string want_tag =
            "XLTM va=fffffe0010008000 len=32 "
            "sha256=d9c2e699586b948f4022c7994ffe14c63a4e8e312ee2aee1ebe51bed85705cfd";
        if (out.find(want_tag) == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s XLTM sha256 line missing:\n%s\n", name, out.c_str());
            ++failures;
        }
        if (out.find("XLTM hex 00000000 303132333435363738393a3b3c3d3e3f") == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s XLTM first hexdump line missing:\n%s\n", name,
                         out.c_str());
            ++failures;
        }
        if (out.find("XLTM va=fffffe0010101000 len=16 <unmapped>") == std::string::npos) {
            std::fprintf(stderr, "FAIL: %s XLTM unmapped line missing:\n%s\n", name, out.c_str());
            ++failures;
        }
        if (out.find("XLTM va=fffffe0010008000 len=16 "
                     "sha256=816b9e7c25d559c5766755b3bbb36654ad451e080ffa93694a793d6eed41f40a") ==
            std::string::npos) {
            std::fprintf(stderr, "FAIL: %s XLTM reg:x1 form missing:\n%s\n", name, out.c_str());
            ++failures;
        }
        std::FILE *f = std::fopen(file.c_str(), "rb");
        char fb[64] = {};
        const size_t n = f != nullptr ? std::fread(fb, 1, sizeof(fb), f) : 0;
        if (f != nullptr)
            std::fclose(f);
        std::string fhex;
        for (size_t i = 0; i < n && i < 32; ++i) {
            char t[4];
            std::snprintf(t, sizeof(t), "%02x", static_cast<unsigned>(static_cast<uint8_t>(fb[i])));
            fhex += t;
        }
        if (n != 32 || fhex != "303132333435363738393a3b3c3d3e3f"
                            "404142434445464748494a4b4c4d4e4f") {
            std::fprintf(stderr, "FAIL: %s XLTM raw file n=%zu hex=%s\n", name, n, fhex.c_str());
            ++failures;
        }
    }
    /* XLT_DUMP_VA_AT in kernelcache link space: link = runtime - anchor + 0x951c000.  The JIT
     * splits there (dump_split_va) so the pre-block hook sees the pc. */
    {
        Host host;
        host.put(kCode + 0x00, 0xd2800088);
        host.put(kCode + 0x04, 0xeb08001f);
        host.put(kCode + 0x08, 0x14000002);
        host.put(kCode + 0x0c, 0xd503201f);
        host.put(kCode + 0x10, 0xd503201f);
        host.put(kCode + 0x14, 0xd503201f);
        host.put(kCode + 0x18, 0x14000000);
        for (unsigned i = 0; i < 16; ++i)
            host.ram[kTag - kBase + i] = static_cast<uint8_t>(0x70 + i);
        const uint64_t link_pc = (kCode + 0x10) - kCode + 0x951c000ull;
        setenv("XLT_DUMP_VA_AT", std::to_string(link_pc).c_str(), 1);
        setenv("XLT_DUMP_VA", (std::to_string(kTag) + ":16").c_str(), 1);
        std::fflush(stderr);
        CpuRegs regs{};
        regs.pc = kCode;
        regs.sp = kBase + 0x4000;
        std::string err;
        HostOps h = host.ops();
        LibXlt lib(h);
        Stats stats{};
        (void)lib.run(&regs, 2000, false, &stats, &err);
        unsetenv("XLT_DUMP_VA_AT");
        unsetenv("XLT_DUMP_VA");
        std::fflush(stderr);
        const std::string out = read_file(err_path.c_str());
        if (out.find("XLTM va=fffffe0010008000 len=16 "
                     "sha256=fbd8c6b1cd3c16e5a21471cd88e33224c138bdcd856586f752c28bedadc181fd") ==
            std::string::npos) {
            std::fprintf(stderr, "FAIL: jit XLTM dump-at link pc missing:\n%s\n", out.c_str());
            ++failures;
        }
        if (regs.halted != 0) {
            std::fprintf(stderr, "FAIL: XLT_DUMP_VA_AT halted the run\n");
            ++failures;
        }
        std::remove("/tmp/xlt-dump-va-test.bin");
    }

    std::fflush(stderr);
    dup2(saved, 2);
    close(saved);
    if (failures == 0) std::printf("p2_dump_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
