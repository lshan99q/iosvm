/* M1.27: XLT_CALL_TRACE — a bl inside the debug window must print one XLTC line with the
 * callee's result when execution reaches the return address, in the interpreter.  The window
 * is given as a full guest VA range; the engine still needs its kernel anchor, which the
 * executable's own entry pattern (mov x8,#4; cmp x8,x8) provides at run time. */
#include <cstdio>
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
} // namespace

int main() {
    Host host;
    host.put(kCode + 0x00, 0xd2800088); /* mov x8, #4: kernel-entry pattern */
    host.put(kCode + 0x04, 0xeb08001f); /* cmp x8, x8 */
    host.put(kCode + 0x08, 0x9400000e); /* bl kCode + 0x40 */
    host.put(kCode + 0x0c, 0xd503201f); /* nop: the return address */
    host.put(kCode + 0x10, 0x14000000); /* b .: spin here after the traced call */
    host.put(kCode + 0x40, 0xd28000e0); /* mov x0, #7 */
    host.put(kCode + 0x44, 0xd65f03c0); /* ret */
    host.put(kCode + 0x48, 0xd4000002); /* hvc #0: end of the slice */

    const std::string trace = "/tmp/xlt-call-trace-test.stderr";
    std::fflush(stderr);
    int saved = dup(fileno(stderr));
    int fd = open(trace.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    dup2(fd, fileno(stderr));
    setenv("XLT_CALL_TRACE", "0xfffffe0010001000:0xfffffe0010001100", 1);

    int failures = 0;
    {
        HostOps h = host.ops();
        CpuRegs regs{};
        regs.pc = kCode;
        P2Engine engine(&h, &regs);
        engine.activate();
        engine.set_slice_mode(true);
        std::string err;
        uint64_t steps = 0;
        (void)engine.run(16, &steps, &err);
        if (regs.x[0] != 7) {
            std::fprintf(stderr, "FAIL: callee result x0=%llu, expected 7\n",
                         (unsigned long long)regs.x[0]);
            ++failures;
        }
    }
    std::fflush(stderr);
    dup2(saved, fileno(stderr));
    close(saved);
    close(fd);

    if (!contains(trace.c_str(), "XLTC pc=0xfffffe0010001008 tgt=0xfffffe0010001040 ret=0xfffffe001000100c")) {
        std::fprintf(stderr, "FAIL: no XLTC line for the traced bl (see %s)\n", trace.c_str());
        ++failures;
    } else if (!contains(trace.c_str(), "x0=0x7")) {
        std::fprintf(stderr, "FAIL: XLTC line missing the callee result x0=0x7\n");
        ++failures;
    }
    /* The JIT path must materialise a block that references the arm/check helpers and print
     * the same XLTC line (this is where a missing symbol used to kill every block). */
    {
        std::fflush(stderr);
        int saved2 = dup(fileno(stderr));
        int fd2 = open(trace.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
        dup2(fd2, fileno(stderr));
        HostOps h = host.ops();
        CpuRegs regs{};
        regs.pc = kCode;
        setenv("XLT_JIT_THRESHOLD", "1", 1);
        LibXlt lib(h);
        std::string err;
        if (!lib.init(&err)) {
            std::fflush(stderr);
            dup2(saved2, fileno(stderr));
            close(saved2);
            close(fd2);
            std::fprintf(stderr, "FAIL: LibXlt init: %s\n", err.c_str());
            ++failures;
        } else {
            Stats stats{};
            (void)lib.run(&regs, 8, false, &stats, &err);
            std::fflush(stderr);
            dup2(saved2, fileno(stderr));
            close(saved2);
            close(fd2);
            if (!contains(trace.c_str(), "XLTC")) {
                std::fprintf(stderr, "FAIL: JIT path printed no XLTC line\n");
                ++failures;
            }
        }
    }
    unsetenv("XLT_CALL_TRACE");
    if (failures == 0) std::printf("p2_call_trace_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
