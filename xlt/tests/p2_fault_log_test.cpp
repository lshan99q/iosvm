// SPDX-License-Identifier: MIT
/*
 * p2_fault_log_test — verify SYNC_FAULT and FAULT_DIAG logging are gated by
 * XLT_FAULT_LOG / XLT_FAULT_DIAG and rate-limited by XLT_FAULT_DIAG_MAX.
 */
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace
{

int failures = 0;
int checks = 0;

void check(bool condition, const char *what)
{
    checks++;
    if (!condition) {
        std::fprintf(stdout, "FAIL: %s\n", what);
        failures++;
    }
}

size_t count_substr(const std::string &haystack, const char *needle)
{
    size_t count = 0;
    size_t pos = 0;
    const size_t nlen = std::strlen(needle);
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        count++;
        pos += nlen;
    }
    return count;
}

template <typename Fn>
std::string capture_stderr(Fn &&fn)
{
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0)
        return {};
    std::fflush(stderr);
    const int saved = dup(STDERR_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);

    fn();

    std::fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);

    std::string out;
    char buf[512];
    ssize_t n = 0;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0)
        out.append(buf, static_cast<size_t>(n));
    close(fds[0]);
    return out;
}

} // namespace

int main()
{
    unsetenv("XLT_FAULT_LOG");
    unsetenv("XLT_FAULT_DIAG");
    unsetenv("XLT_FAULT_DIAG_MAX");

    {
        xlt::HostOps host{};
        xlt::CpuRegs regs{};
        xlt::P2Engine engine(&host, &regs);
        const std::string out = capture_stderr([&]() {
            engine.record_sync_fault(0x24u, 0x4u, 0x1000, 0x2000, true);
            engine.record_sync_fault(0x24u, 0x4u, 0x1004, 0x2004, true);
        });
        check(out.empty(), "default env emits no SYNC_FAULT or FAULT_DIAG");
    }

    {
        setenv("XLT_FAULT_LOG", "0", 1);
        setenv("XLT_FAULT_DIAG", "0", 1);
        xlt::HostOps host{};
        xlt::CpuRegs regs{};
        xlt::P2Engine engine(&host, &regs);
        const std::string out = capture_stderr([&]() {
            engine.record_sync_fault(0x24u, 0x4u, 0x1000, 0x2000, true);
        });
        check(out.empty(), "XLT_FAULT_LOG=0 and XLT_FAULT_DIAG=0 emit nothing");
    }

    {
        setenv("XLT_FAULT_LOG", "1", 1);
        unsetenv("XLT_FAULT_DIAG");
        setenv("XLT_FAULT_DIAG_MAX", "2", 1);
        xlt::HostOps host{};
        xlt::CpuRegs regs{};
        xlt::P2Engine engine(&host, &regs);
        const std::string out = capture_stderr([&]() {
            for (int i = 0; i < 4; i++)
                engine.record_sync_fault(0x24u, 0x4u, 0x1000 + i * 4, 0x2000 + i * 4, true);
        });
        check(count_substr(out, "xlt: SYNC_FAULT ") == 4, "XLT_FAULT_LOG=1 emits 4 SYNC_FAULT lines");
        check(count_substr(out, "xlt: FAULT_DIAG insn=") == 2, "XLT_FAULT_DIAG_MAX=2 caps FAULT_DIAG at 2");
        check(count_substr(out, "FAULT_DIAG cpu=0 suppressed after 2 entries") == 1,
              "suppression notice emitted once");
    }

    {
        unsetenv("XLT_FAULT_LOG");
        setenv("XLT_FAULT_DIAG", "1", 1);
        setenv("XLT_FAULT_DIAG_MAX", "1", 1);
        xlt::HostOps host{};
        xlt::CpuRegs regs{};
        xlt::P2Engine engine(&host, &regs);
        const std::string out = capture_stderr([&]() {
            for (int i = 0; i < 3; i++)
                engine.record_sync_fault(0x24u, 0x4u, 0x3000 + i * 4, 0x4000 + i * 4, true);
        });
        check(count_substr(out, "xlt: SYNC_FAULT ") == 0, "XLT_FAULT_DIAG=1 alone emits no SYNC_FAULT");
        check(count_substr(out, "xlt: FAULT_DIAG insn=") == 1, "XLT_FAULT_DIAG=1 emits 1 FAULT_DIAG");
        check(count_substr(out, "FAULT_DIAG cpu=0 suppressed after 1 entries") == 1,
              "suppression notice emitted once for XLT_FAULT_DIAG");
    }

    unsetenv("XLT_FAULT_LOG");
    unsetenv("XLT_FAULT_DIAG");
    unsetenv("XLT_FAULT_DIAG_MAX");
    unsetenv("XLT_UNDEF_LOG");

    {
        /* XLT_UNDEF_LOG default off vs deduplicated logging when enabled. */
        uint8_t ram[4096] = {};
        /* 0x00000000 = UDF #0; repeat twice at 0x40000000 and 0x40000004. */
        xlt::HostOps host{};
        host.ram = ram;
        host.ram_base = 0x40000000ULL;
        host.ram_size = sizeof(ram);
        host.sysreg_trap = [](void *, uint32_t, int, uint64_t, int) -> int { return 1; };

        {
            xlt::CpuRegs regs{};
            xlt::P2Engine engine(&host, &regs);
            const std::string out = capture_stderr([&]() {
                (void)engine.sysreg_trap_check(0xc000u, 0, 0x40000000ULL);
            });
            check(count_substr(out, "UNDEF-DIAG") == 0,
                  "XLT_UNDEF_LOG default off emits no UNDEF-DIAG");
        }

        {
            setenv("XLT_UNDEF_LOG", "1", 1);
            xlt::CpuRegs regs{};
            xlt::P2Engine engine(&host, &regs);
            const std::string out = capture_stderr([&]() {
                (void)engine.sysreg_trap_check(0xc000u, 0, 0x40000000ULL);
                (void)engine.sysreg_trap_check(0xc000u, 0, 0x40000004ULL);
                (void)engine.sysreg_trap_check(0xc001u, 1, 0x40000008ULL);
            });
            check(count_substr(out, "xlt: UNDEF-DIAG kind=sysreg_trap") == 2,
                  "XLT_UNDEF_LOG=1 deduplicates identical (el, extra, code) entries");
            unsetenv("XLT_UNDEF_LOG");
        }
    }

    {
        /* XLT_BAD_FAULT_LOG: silent on normal L3 demand paging / COW writes,
         * deduplicated output on abnormal EL0 faults (align, low VA, non-canonical). */
        xlt::HostOps host{};
        xlt::CpuRegs regs{};
        xlt::P2Engine engine(&host, &regs);

        unsetenv("XLT_BAD_FAULT_LOG");
        const std::string off_out = capture_stderr([&]() {
            engine.record_sync_fault(0x24u, 0x21u, 0x180001000ULL, 0x180002003ULL, true);
        });
        check(count_substr(off_out, "BAD-FAULT") == 0,
              "XLT_BAD_FAULT_LOG default off emits nothing");

        setenv("XLT_BAD_FAULT_LOG", "1", 1);
        /* Enable TBI0 (TCR_EL1 bit 37) to verify benign TBI0-tagged L3 demand paging
         * (e.g. 0x8000000100cf0000) is suppressed while real PAC corruption is logged. */
        engine.sysreg_write(0xc102u, (1ULL << 37) | 17ULL);
        const std::string on_out = capture_stderr([&]() {
            /* Normal L3 demand paging (fsc=7), TBI0-tagged L3 demand paging, and COW write (fsc=0xf, w=1): suppressed */
            engine.record_sync_fault(0x24u, 0x07u, 0x180001000ULL, 0x16fd00000ULL, true);
            engine.record_sync_fault(0x24u, 0x47u, 0x180001002ULL, 0x8000000100cf0000ULL, true);
            engine.record_sync_fault(0x24u, 0x4fu, 0x180001004ULL, 0x16fd00000ULL, true);
            /* Alignment fault (fsc=0x21), repeated twice -> logged once */
            engine.record_sync_fault(0x24u, 0x21u, 0x180001010ULL, 0x16fd00003ULL, true);
            engine.record_sync_fault(0x24u, 0x21u, 0x180001010ULL, 0x16fd00007ULL, true);
            /* Non-canonical / PAC failure VA -> logged once */
            engine.record_sync_fault(0x24u, 0x04u, 0x180001020ULL, 0x0040000180000000ULL, true);
            /* Low-4GiB NULL deref -> logged once */
            engine.record_sync_fault(0x24u, 0x07u, 0x180001030ULL, 0x18ULL, true);
        });
        check(count_substr(on_out, "xlt: BAD-FAULT ") == 3,
              "XLT_BAD_FAULT_LOG emits 3 deduplicated entries for align/pac/low_va only");
        check(count_substr(on_out, "reason=data_align") == 1 &&
                  count_substr(on_out, "reason=non_canonical_or_pac") == 1 &&
                  count_substr(on_out, "reason=low_va") == 1,
              "XLT_BAD_FAULT_LOG tags align, non_canonical_or_pac, and low_va reasons");
        unsetenv("XLT_BAD_FAULT_LOG");
    }

    if (failures != 0) {
        std::fprintf(stdout, "p2_fault_log_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_fault_log_test: %d/%d checks passed\n", checks, checks);
    return 0;
}
