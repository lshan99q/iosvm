// SPDX-License-Identifier: MIT
/*
 * pac_test.cpp — the identity pointer-authentication model and the HINT split.
 *
 * AVPBooter (arm64e) signs and authenticates pointers around every call, and the
 * QEMU accelerator runs the engine in cooperative slice mode. Two engine bugs
 * made that bring-up stop dead:
 *
 *   - HINT #0 (NOP) was grouped with WFI, so every `nop` set the WFI stall flag
 *     and the accel parked the vCPU forever.
 *   - The PAC family was undecoded (EC=0), and XPACLRI (hint #7) was mapped to
 *     WFE, which parked the vCPU just like the NOP bug.
 *
 * This test pins the fix from the guest-visible side: PAC instructions execute
 * as identity operations (registers untouched, no exception), authenticated
 * branches behave like the plain branch, and only WFI/WFE actually yield.
 */
#include "p2.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace xlt;

namespace
{

int failures = 0;
int checks = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

uint64_t read_mem(void *, uint64_t, unsigned)
{
    return 0;
}

void write_mem(void *, uint64_t, uint64_t, unsigned) {}

void fatal(void *, const char *, int)
{
    std::abort();
}

[[noreturn]] void fatal_abort(void *, const char *, int)
{
    std::abort();
}

struct Host {
    uint8_t *ram = nullptr;
    unsigned hvc_calls = 0;
};

void host_hvc(void *opaque, CpuRegs *regs, uint32_t imm)
{
    auto *host = static_cast<Host *>(opaque);
    host->hvc_calls++;
    (void)imm;
    regs->halted = 1;
    regs->exit_code = 0;
}

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;

void put_word(uint8_t *ram, uint64_t offset, uint32_t word)
{
    std::memcpy(ram + offset, &word, sizeof(word));
}

struct Run {
    int rc = 0;
    uint64_t executed = 0;
    std::string error;
    unsigned hvc_calls = 0;
    bool yielded = false;
};

/* Runs the program at kRamBase and reports the slice/yield outcome. */
Run run_program(const uint32_t *words, size_t count, CpuRegs *regs, Host &host, HostOps &ops)
{
    Run run;
    std::memset(host.ram, 0, kRamSize);
    for (size_t i = 0; i < count; i++)
        put_word(host.ram, i * 4, words[i]);

    P2Engine engine(&ops, regs);
    engine.activate(); /* direct P2Engine::run() caller: no SCTLR.M, no GIC */
    engine.set_slice_mode(true);
    regs->pc = kRamBase;
    host.hvc_calls = 0;
    run.rc = engine.run(4096, &run.executed, &run.error);
    run.yielded = engine.take_wfi_yield();
    run.hvc_calls = host.hvc_calls;
    return run;
}

} // namespace

int main()
{
    Host host;
    host.ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (host.ram == nullptr)
        return 2;

    HostOps ops;
    ops.ram = host.ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.hvc = host_hvc;
    ops.opaque = &host;
    ops.fatal = fatal_abort;

    /* Signing, authenticating and stripping are identity operations: the modifier
     * forms copy the pointer into Xd, the Z forms and XPAC leave Xd alone, and
     * nothing raises an exception. */
    {
        const uint32_t program[] = {
            0xdac10041u, /* pacia x1, x2      */
            0xdac10883u, /* pacda x3, x4      */
            0xdac110c5u, /* autia x5, x6      */
            0xdac11d07u, /* autdb x7, x8      */
            0xdac123e0u, /* paciza x0         */
            0xdac12be9u, /* pacdza x9         */
            0xdac133f1u, /* autiza x17        */
            0xdac13feau, /* autdzb x10        */
            0xdac143feu, /* xpaci x30         */
            0xdac147ebu, /* xpacd x11         */
            0xd50320ffu, /* xpaclri           */
            0xd503201fu, /* nop               */
            0xd4000002u, /* hvc #0            */
        };
        CpuRegs regs{};
        regs.x[0] = 0x0000000f00000001ULL;
        regs.x[1] = 0x0000000f00000011ULL; /* pacia x1, x2: Xd=x1 stays */
        regs.x[2] = 0x0000000f00000002ULL;
        regs.x[3] = 0x0000000f00000013ULL; /* pacda x3, x4: Xd=x3 stays */
        regs.x[5] = 0x0000000f00000015ULL; /* autia x5, x6: Xd=x5 stays */
        regs.x[7] = 0x0000000f00000017ULL; /* autdb x7, x8: Xd=x7 stays */
        regs.x[4] = 0x0000000f00000004ULL;
        regs.x[6] = 0x0000000f00000006ULL;
        regs.x[8] = 0x0000000f00000008ULL;
        regs.x[9] = 0x0000000f00000009ULL;
        regs.x[10] = 0x0000000f0000000aULL;
        regs.x[11] = 0x0000000f0000000bULL;
        regs.x[17] = 0x0000000f00000011ULL;
        regs.x[30] = 0x0000000f0000001eULL;
        regs.sp = kRamBase + 0x1000;

        Run run = run_program(program, sizeof(program) / sizeof(program[0]), &regs, host, ops);
        CHECK(run.rc == 0);
        CHECK(run.error.empty());
        CHECK(regs.halted == 1);
        CHECK(run.hvc_calls == 1);
        CHECK(!run.yielded); /* nothing in the block may park the vCPU */
        /* Two-register PACIA/PACDA/AUTIA/AUTDB take Xn as the *modifier*: the
         * pseudocode signs/authenticates Xd itself, so under identity PAC Xd is
         * unchanged and the modifier must not be copied into it (M1.19: that copy
         * put iBoot2's 0xe4fe salt into a code pointer). */
        CHECK(regs.x[1] == 0x0000000f00000011ULL); /* pacia  x1, x2 keeps Xd */
        CHECK(regs.x[3] == 0x0000000f00000013ULL); /* pacda  x3, x4 keeps Xd */
        CHECK(regs.x[5] == 0x0000000f00000015ULL); /* autia  x5, x6 keeps Xd */
        CHECK(regs.x[7] == 0x0000000f00000017ULL); /* autdb  x7, x8 keeps Xd */
        CHECK(regs.x[0] == 0x0000000f00000001ULL);  /* paciza x0 keeps Xd  */
        CHECK(regs.x[9] == 0x0000000f00000009ULL);  /* pacdza x9 keeps Xd  */
        CHECK(regs.x[17] == 0x0000000f00000011ULL); /* autiza x17 keeps Xd  */
        CHECK(regs.x[10] == 0x0000000f0000000aULL); /* autdzb x10 keeps Xd  */
        CHECK(regs.x[30] == 0x0000000f0000001eULL); /* xpaci x30 keeps Xd   */
        CHECK(regs.x[11] == 0x0000000f0000000bULL); /* xpacd x11 keeps Xd   */
        /* No synchronous exception was taken: pc never reached a vector. */
        CHECK(regs.pc >= kRamBase && regs.pc <= kRamBase + 4 * 13 + 4);
    }

    /* RETAA/RETAB authenticate X30: with identity auth they must branch exactly
     * like RET, and AUTIA before them must not poison the return address. */
    {
        const uint32_t program[] = {
            0xdac123e0u, /* paciza x0   */
            0xd65f0bffu, /* retaa       */
            0x00000000u, /* never reached */
        };
        CpuRegs regs{};
        regs.x[30] = kRamBase + 0x800; /* "return" into a hvc at +0x800 */
        regs.sp = kRamBase + 0x1000;

        std::memset(host.ram, 0, kRamSize);
        put_word(host.ram, 0x800, 0xd4000002u);
        for (size_t i = 0; i < sizeof(program) / sizeof(program[0]); i++)
            put_word(host.ram, i * 4, program[i]);
        P2Engine engine(&ops, &regs);
        engine.activate();
        engine.set_slice_mode(true);
        regs.pc = kRamBase;
        uint64_t executed = 0;
        std::string error;
        host.hvc_calls = 0;
        const int rc = engine.run(4096, &executed, &error);
        CHECK(rc == 0);
        CHECK(regs.halted == 1);
        CHECK(host.hvc_calls == 1);
        CHECK(!engine.take_wfi_yield());
    }

    /* The split that caused the bring-up stall: NOP must not yield, WFI must. */
    {
        const uint32_t nops[] = {0xd503201fu, 0xd503201fu, 0xd503201fu, 0xd4000002u};
        CpuRegs regs{};
        regs.sp = kRamBase + 0x1000;
        Run run = run_program(nops, sizeof(nops) / sizeof(nops[0]), &regs, host, ops);
        CHECK(run.rc == 0);
        CHECK(regs.halted == 1);
        CHECK(run.hvc_calls == 1);
        CHECK(!run.yielded);
    }
    {
        const uint32_t wfi[] = {0xd503207fu}; /* wfi */
        CpuRegs regs{};
        regs.sp = kRamBase + 0x1000;
        Run run = run_program(wfi, sizeof(wfi) / sizeof(wfi[0]), &regs, host, ops);
        CHECK(run.rc == 0);
        CHECK(regs.halted == 0);
        CHECK(run.yielded); /* WFI still ends the slice */
    }

    std::free(host.ram);
    if (failures != 0) {
        std::fprintf(stderr, "pauth (identity PAC + NOP/WFI split): %d/%d checks FAILED\n", failures,
                     checks);
        return 1;
    }
    std::printf("pauth (identity PAC + NOP/WFI split): %d checks passed\n", checks);
    return 0;
}
