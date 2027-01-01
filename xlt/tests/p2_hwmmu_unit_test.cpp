// SPDX-License-Identifier: MIT
/*
 * p2_hwmmu_unit_test.cpp — M9.1 Phase 1 unit & concurrency stress test suite for the
 * KVM micro-monitor + Ring-0 Shadow MMU + PCID + HwMmuExTable subsystem.
 */
#include "hwmmu/hwmmu_abi.h"
#include "hwmmu/kvm_vcpu.h"
#include "hwmmu/kvm_vm.h"

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <thread>
#include <vector>

using namespace xlt::hwmmu;

namespace
{

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                 \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

/* Tiny x86-64 emitter for Ring-3 test kernels placed in the KVM JIT arena. */
struct TinyAsm {
    uint8_t *base;
    size_t pos;
    void u8(uint8_t v) { base[pos++] = v; }
    void u32(uint32_t v)
    {
        std::memcpy(base + pos, &v, 4);
        pos += 4;
    }
    void u64(uint64_t v)
    {
        std::memcpy(base + pos, &v, 8);
        pos += 8;
    }
    void align16()
    {
        while (pos & 15u)
            u8(0x90);
    }
    /* mov rax, imm64 */
    void mov_rax_imm64(uint64_t v)
    {
        u8(0x48); u8(0xB8); u64(v);
    }
    /* mov rdi, imm64 */
    void mov_rdi_imm64(uint64_t v)
    {
        u8(0x48); u8(0xBF); u64(v);
    }
    /* mov rsi, imm64 */
    void mov_rsi_imm64(uint64_t v)
    {
        u8(0x48); u8(0xBE); u64(v);
    }
    /* mov rdx, imm64 */
    void mov_rdx_imm64(uint64_t v)
    {
        u8(0x48); u8(0xBA); u64(v);
    }
    /* mov rcx, imm64 */
    void mov_rcx_imm64(uint64_t v)
    {
        u8(0x48); u8(0xB9); u64(v);
    }
    /* mov rbx, imm64 */
    void mov_rbx_imm64(uint64_t v)
    {
        u8(0x48); u8(0xBB); u64(v);
    }
    /* mov rax, [rsi] (returns offset of faulting instruction!) */
    uint32_t load_rax_from_rsi()
    {
        uint32_t off = static_cast<uint32_t>(pos);
        u8(0x48); u8(0x8B); u8(0x06); /* mov rax, [rsi] */
        return off;
    }
    /* mov [rsi], rax (returns offset of faulting instruction!) */
    uint32_t store_rax_to_rsi()
    {
        uint32_t off = static_cast<uint32_t>(pos);
        u8(0x48); u8(0x89); u8(0x06); /* mov [rsi], rax */
        return off;
    }
    /* mov [r15 + disp8], reg (reg: 0=rax, 3=rbx) */
    void store_r15_off(uint8_t disp8, uint8_t reg)
    {
        u8(0x49); u8(0x89); u8(static_cast<uint8_t>(0x47u | ((reg & 7u) << 3))); u8(disp8);
    }
    /* mov reg, [r15 + disp8] */
    void load_r15_off(uint8_t disp8, uint8_t reg)
    {
        u8(0x49); u8(0x8B); u8(static_cast<uint8_t>(0x47u | ((reg & 7u) << 3))); u8(disp8);
    }
    /* int 0x80 */
    void int80()
    {
        u8(0xCD); u8(0x80);
    }
    /* Exit to host with reason, next_pc */
    void emit_exit(uint64_t reason, uint64_t next_pc)
    {
        mov_rdi_imm64(reason);
        mov_rsi_imm64(next_pc);
        mov_rax_imm64(HWMMU_SYS_EXIT_HOST);
        int80();
    }
    /* Ring-3 cold abort stub: stores RBX into CpuRegs::x[1] (offset 8) to prove GPR survival,
     * then exits with HWMMU_EXIT_COLD_ABORT and next_pc = 0xDEAD0001. */
    uint32_t emit_cold_abort_stub(uint64_t tag)
    {
        align16();
        uint32_t off = static_cast<uint32_t>(pos);
        store_r15_off(8, 3); /* CpuRegs::x[1] = RBX */
        emit_exit(HWMMU_EXIT_COLD_ABORT, tag);
        return off;
    }
};

/* Helpers to write 64-bit little-endian values into guest RAM. */
void write_ram64(uint8_t *ram, uint64_t ram_base, uint64_t pa, uint64_t val)
{
    std::memcpy(ram + (pa - ram_base), &val, 8);
}

uint64_t read_ram64(const uint8_t *ram, uint64_t ram_base, uint64_t pa)
{
    uint64_t v = 0;
    std::memcpy(&v, ram + (pa - ram_base), 8);
    return v;
}

/* Build a 16 KiB granule Stage-1 table (T0SZ/T1SZ=16 -> 48-bit VA, start_level=0:
 * L0 (1 bit, bit 47), L1 (11 bits, 46:36), L2 (11 bits, 35:25, 32 MiB blocks), L3 (11 bits, 24:14, 16 KiB pages)). */
struct Stage1Builder16K {
    uint8_t *ram;
    uint64_t ram_base;
    uint64_t next_table_pa;

    uint64_t alloc_table()
    {
        uint64_t pa = next_table_pa;
        next_table_pa += 16384ULL;
        std::memset(ram + (pa - ram_base), 0, 16384);
        return pa;
    }

    uint64_t ensure_table(uint64_t tbl_pa, uint64_t idx)
    {
        uint64_t e = read_ram64(ram, ram_base, tbl_pa + idx * 8ULL);
        if ((e & 3ULL) == 3ULL)
            return e & 0x0000ffffffffc000ULL;
        uint64_t child = alloc_table();
        write_ram64(ram, ram_base, tbl_pa + idx * 8ULL, child | 3ULL);
        return child;
    }

    /* Map a 16 KiB L3 page with given AP/XN/AF bits. */
    void map_16k(uint64_t l0_pa, uint64_t va, uint64_t pa, bool ap_ro, bool ap_user,
                 bool uxn = false, bool pxn = false, bool af = true)
    {
        uint64_t i0 = (va >> 47) & 1ULL;
        uint64_t i1 = (va >> 36) & 0x7ffULL;
        uint64_t i2 = (va >> 25) & 0x7ffULL;
        uint64_t i3 = (va >> 14) & 0x7ffULL;
        uint64_t l1 = ensure_table(l0_pa, i0);
        uint64_t l2 = ensure_table(l1, i1);
        uint64_t l3 = ensure_table(l2, i2);
        uint64_t desc = (pa & 0x0000ffffffffc000ULL) | 3ULL; /* L3 page */
        if (af) desc |= (1ULL << 10);
        if (ap_ro) desc |= (1ULL << 7);
        if (ap_user) desc |= (1ULL << 6);
        if (pxn) desc |= (1ULL << 53);
        if (uxn) desc |= (1ULL << 54);
        write_ram64(ram, ram_base, l3 + i3 * 8ULL, desc);
    }

    /* Map a 32 MiB L2 block. */
    void map_32m_block(uint64_t l0_pa, uint64_t va, uint64_t pa, bool ap_ro, bool ap_user)
    {
        uint64_t i0 = (va >> 47) & 1ULL;
        uint64_t i1 = (va >> 36) & 0x7ffULL;
        uint64_t i2 = (va >> 25) & 0x7ffULL;
        uint64_t l1 = ensure_table(l0_pa, i0);
        uint64_t l2 = ensure_table(l1, i1);
        uint64_t desc = (pa & 0x0000fffffe000000ULL) | 1ULL | (1ULL << 10); /* L2 block + AF */
        if (ap_ro) desc |= (1ULL << 7);
        if (ap_user) desc |= (1ULL << 6);
        write_ram64(ram, ram_base, l2 + i2 * 8ULL, desc);
    }
};

/* Standard 16 KiB granule TCR: T0SZ=16, TG0=16K (2<<14), T1SZ=16 (16<<16), TG1=16K (1<<30),
 * IPS=48-bit (5<<32), TBI0=1 (1<<37), TBI1=1 (1<<38). */
constexpr uint64_t kTcr16K =
    16ULL | (2ULL << 14) | (16ULL << 16) | (1ULL << 30) | (5ULL << 32) | (1ULL << 37) | (1ULL << 38);

} // namespace

int main()
{
    if (!kvm_available()) {
        std::printf("p2_hwmmu_unit_test: SKIP (/dev/kvm unavailable)\n");
        return 0;
    }

    /* Allocate 64 MiB main RAM at PA 0x80000000 (32 MiB aligned for 32M block tests),
     * 64 KiB read-only ROM at PA 0x10000000, and 2 MiB JIT arena. */
    constexpr uint64_t kRamBase = 0x80000000ULL;
    constexpr size_t kRamSize = 64ULL << 20;
    constexpr uint64_t kRomBase = 0x10000000ULL;
    constexpr size_t kRomSize = 64ULL << 10;
    constexpr size_t kJitSize = 2ULL << 20;

    uint8_t *ram = static_cast<uint8_t *>(
        ::mmap(nullptr, kRamSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    uint8_t *rom = static_cast<uint8_t *>(
        ::mmap(nullptr, kRomSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    uint8_t *jit = static_cast<uint8_t *>(
        ::mmap(nullptr, kJitSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    CHECK(ram != MAP_FAILED && rom != MAP_FAILED && jit != MAP_FAILED, "mmap test buffers");

    /* Seed ROM with known pattern */
    write_ram64(rom, kRomBase, kRomBase + 0x100, 0xCAFEBABE12345678ULL);

    std::string err;
    std::vector<KvmRamSlice> slices = {
        {kRamBase, kRamSize, ram, false, true},
        {kRomBase, kRomSize, rom, true, true},
    };
    auto vm = KvmVm::create(slices, jit, kJitSize, &err);
    CHECK(vm != nullptr, ("KvmVm::create failed: " + err).c_str());

    auto vcpu = KvmVcpu::create(vm, 0, &err);
    CHECK(vcpu != nullptr, ("KvmVcpu::create failed: " + err).c_str());

    TinyAsm a{jit, 0};

    /* ---- Emit reusable Ring-3 test stubs ---- */
    /* Stub 1: Read 64-bit value from guest VA in RSI -> store to CpuRegs::x[0], exit NORMAL.
     * Preloads RBX = 0x1122334455667788 so cold abort stub can verify GPR survival! */
    a.align16();
    const uint32_t read_fn_off = static_cast<uint32_t>(a.pos);
    a.mov_rbx_imm64(0x1122334455667788ULL);
    const uint32_t read_fault_off = a.load_rax_from_rsi();
    a.store_r15_off(0, 0); /* CpuRegs::x[0] = RAX */
    a.emit_exit(HWMMU_EXIT_NORMAL, 0x1000);
    const uint32_t read_cold_off = a.emit_cold_abort_stub(0xDEAD0001);

    /* Stub 2: Write CpuRegs::x[0] to guest VA in RSI, exit NORMAL. */
    a.align16();
    const uint32_t write_fn_off = static_cast<uint32_t>(a.pos);
    a.mov_rbx_imm64(0x8877665544332211ULL);
    a.load_r15_off(0, 0); /* RAX = CpuRegs::x[0] */
    const uint32_t write_fault_off = a.store_rax_to_rsi();
    a.emit_exit(HWMMU_EXIT_NORMAL, 0x2000);
    const uint32_t write_cold_off = a.emit_cold_abort_stub(0xDEAD0002);

    /* Stub 3: Touch all 4 x 4K subpages of a 16K page starting at RSI, sum into x[0]. */
    a.align16();
    const uint32_t read4x4k_fn_off = static_cast<uint32_t>(a.pos);
    a.u8(0x48); a.u8(0x8B); a.u8(0x06);                         /* mov rax, [rsi] */
    a.u8(0x48); a.u8(0x03); a.u8(0x86); a.u32(0x1000);          /* add rax, [rsi+0x1000] */
    a.u8(0x48); a.u8(0x03); a.u8(0x86); a.u32(0x2000);          /* add rax, [rsi+0x2000] */
    a.u8(0x48); a.u8(0x03); a.u8(0x86); a.u32(0x3000);          /* add rax, [rsi+0x3000] */
    a.store_r15_off(0, 0);
    a.emit_exit(HWMMU_EXIT_NORMAL, 0x3000);

    /* Stub 4: Touch 16 strides of 2 MiB across a 32 MiB block starting at RSI, sum into x[0]. */
    a.align16();
    const uint32_t read32m_fn_off = static_cast<uint32_t>(a.pos);
    a.u8(0x48); a.u8(0x31); a.u8(0xC0);                         /* xor rax, rax */
    a.mov_rcx_imm64(16);                                        /* mov rcx, 16 */
    const size_t loop_pos = a.pos;
    a.u8(0x48); a.u8(0x03); a.u8(0x06);                         /* add rax, [rsi] */
    a.u8(0x48); a.u8(0x81); a.u8(0xC6); a.u32(0x200000);        /* add rsi, 2 MiB */
    a.u8(0x48); a.u8(0xFF); a.u8(0xC9);                         /* dec rcx */
    a.u8(0x75); a.u8(static_cast<uint8_t>(loop_pos - (a.pos + 1))); /* jnz loop */
    a.store_r15_off(0, 0);
    a.emit_exit(HWMMU_EXIT_NORMAL, 0x4000);

    /* Stub 5: Ring-3 PCID switch via INT 0x80 (SYS_SWITCH_VIEW, 0 VM-Exit!) then read [RSI]. */
    a.align16();
    const uint32_t switch_and_read_off = static_cast<uint32_t>(a.pos);
    a.mov_rax_imm64(HWMMU_SYS_SWITCH_VIEW);
    a.int80();
    a.load_rax_from_rsi();
    a.store_r15_off(0, 0);
    a.emit_exit(HWMMU_EXIT_NORMAL, 0x5000);

    CHECK(vm->register_ex_entry(read_fault_off, read_cold_off), "register read ExTable");
    CHECK(vm->register_ex_entry(write_fault_off, write_cold_off), "register write ExTable");

    /* ---- Test 1: Flat Mode (SCTLR.M=0) Direct RAM Read & Write ---- */
    {
        write_ram64(ram, kRamBase, kRamBase + 0x1238, 0xAABBCCDDEEFF0011ULL);
        vcpu->ctrl()->sctlr_el1 = 0;
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, kRamBase + 0x1238, &err);
        CHECK(r == HWMMU_EXIT_NORMAL, ("T1 flat read exit: " + err).c_str());
        CHECK(vcpu->regs_ptr()->x[0] == 0xAABBCCDDEEFF0011ULL, "T1 flat read value");

        vcpu->regs_ptr()->x[0] = 0x0102030405060708ULL;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, kRamBase + 0x1240, &err);
        CHECK(r == HWMMU_EXIT_NORMAL, "T1 flat write exit");
        CHECK(read_ram64(ram, kRamBase, kRamBase + 0x1240) == 0x0102030405060708ULL,
              "T1 flat write value");
        std::printf("  PASS T1: Flat mode (SCTLR.M=0) read/write\n");
    }

    /* ---- Build AArch64 16 KiB Stage-1 Page Tables in Guest RAM ---- */
    /* Place page tables at kRamBase + 0x100000 (1 MiB offset). */
    Stage1Builder16K pt{ram, kRamBase, kRamBase + 0x100000ULL};
    const uint64_t ttbr0_root = pt.alloc_table();
    const uint64_t ttbr1_root = pt.alloc_table();

    /* Data pages in RAM:
     *   PA_A = kRamBase + 0x200000 (16 KiB page, mapped RW at VA 0x100000)
     *   PA_B = kRamBase + 0x204000 (16 KiB page, mapped RO at VA 0x104000, and RW at VA 0x108000)
     *   PA_K = kRamBase + 0x208000 (16 KiB page, mapped EL1-only at TTBR1 VA 0xfffffe0000004000)
     *   PA_U = kRamBase + 0x20C000 (16 KiB page, mapped EL0+EL1 RW at VA 0x200000 for PAN test)
     *   PA_MMIO = 0x09000000       (non-RAM MMIO PA, mapped RW at VA 0x300000)
     *   PA_ROM  = kRomBase         (readonly ROM region, mapped RW in Guest PTE at VA 0x304000)
     *   PA_32M  = kRamBase + 0x2000000 (32 MiB aligned block, mapped RW at VA 0x40000000) */
    const uint64_t pa_a = kRamBase + 0x200000ULL;
    const uint64_t pa_b = kRamBase + 0x204000ULL;
    const uint64_t pa_k = kRamBase + 0x208000ULL;
    const uint64_t pa_u = kRamBase + 0x20C000ULL;
    const uint64_t pa_mmio = 0x09000000ULL;
    const uint64_t pa_32m = kRamBase + 0x2000000ULL;

    pt.map_16k(ttbr0_root, 0x100000ULL, pa_a, false, false); /* EL1 RW */
    pt.map_16k(ttbr0_root, 0x104000ULL, pa_b, true, false);  /* EL1 RO */
    pt.map_16k(ttbr0_root, 0x108000ULL, pa_b, false, false); /* EL1 RW alias */
    pt.map_16k(ttbr0_root, 0x200000ULL, pa_u, false, true);  /* EL0+EL1 RW (PAN target) */
    pt.map_16k(ttbr0_root, 0x300000ULL, pa_mmio, false, false);
    pt.map_16k(ttbr0_root, 0x304000ULL, kRomBase, false, false);
    pt.map_32m_block(ttbr0_root, 0x40000000ULL, pa_32m, false, false);

    const uint64_t kern_va = 0xfffffe0000004000ULL; /* PML4[508] XNU kernel VA */
    pt.map_16k(ttbr1_root, kern_va, pa_k, false, false);

    /* Configure MMU-on EL1 state */
    KvmVcpuCtrl *c = vcpu->ctrl();
    c->sctlr_el1 = 1ULL;
    c->tcr_el1 = kTcr16K;
    c->ttbr0_el1 = (1ULL << 48) | ttbr0_root; /* ASID=1 */
    c->ttbr1_el1 = (2ULL << 48) | ttbr1_root; /* ASID=2 */
    c->mmu_mode = 1u; /* EL1 PAN=0 */
    c->pstate = 0x3c5u;
    c->sprr_config_el1 = 0;

    /* ---- Test 2: 16 KiB Page -> 4x4K x86 PTE Batch Fill (1 #PF for all 4 subpages!) ---- */
    {
        write_ram64(ram, kRamBase, pa_a + 0x0000, 100);
        write_ram64(ram, kRamBase, pa_a + 0x1000, 200);
        write_ram64(ram, kRamBase, pa_a + 0x2000, 300);
        write_ram64(ram, kRamBase, pa_a + 0x3000, 400);
        uint64_t pf_before = c->stat_pf_total;
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read4x4k_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL, "T2 16K 4x4K read exit");
        CHECK(vcpu->regs_ptr()->x[0] == 1000ULL, "T2 16K sum == 1000");
        CHECK(c->stat_pf_total - pf_before == 1ULL, "T2 all 4 subpages resolved in exactly 1 #PF!");
        /* Second call should incur 0 #PFs! */
        pf_before = c->stat_pf_total;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read4x4k_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && c->stat_pf_total == pf_before, "T2 cached 0 #PF");
        std::printf("  PASS T2: 16 KiB Stage-1 -> 4x4K batch fill (1 #PF, then 0 #PF)\n");
    }

    /* ---- Test 3: 32 MiB L2 Block -> 16x2M Huge PDE Batch Fill (1 #PF across 32 MiB!) ---- */
    {
        for (uint64_t i = 0; i < 16; ++i)
            write_ram64(ram, kRamBase, pa_32m + (i << 21), i + 1);
        uint64_t pf_before = c->stat_pf_total;
        uint64_t f2m_before = c->stat_pf_filled_2m;
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read32m_fn_off, 0x40000000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL, "T3 32M block read exit");
        CHECK(vcpu->regs_ptr()->x[0] == 136ULL, "T3 32M sum(1..16) == 136");
        CHECK(c->stat_pf_total - pf_before == 1ULL, "T3 entire 32 MiB resolved in 1 #PF!");
        CHECK(c->stat_pf_filled_2m - f2m_before == 16ULL, "T3 filled 16 x 2 MiB huge PDEs!");
        std::printf("  PASS T3: 32 MiB L2 block -> 16x2M huge PDE batch fill (1 #PF)\n");
    }

    /* ---- Test 4: High-Half TTBR1 Kernel VA (PML4[508]) & EL0 Isolation ---- */
    {
        write_ram64(ram, kRamBase, pa_k + 0x20, 0xFEEDFACECAFE0001ULL);
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, kern_va + 0x20, &err);
        CHECK(r == HWMMU_EXIT_NORMAL, "T4 EL1 TTBR1 read exit");
        CHECK(vcpu->regs_ptr()->x[0] == 0xFEEDFACECAFE0001ULL, "T4 EL1 TTBR1 value");

        /* Switch to EL0: TTBR1 must fault via HwMmuExTable -> cold_abort_stub! */
        c->mmu_mode = 3u;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, kern_va + 0x20, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT, "T4 EL0 TTBR1 must redirect to cold abort");
        CHECK(c->fault_kind == HWMMU_FAULT_PF_ABORT, "T4 fault_kind == PF_ABORT");
        CHECK(c->fault_va == kern_va + 0x20, "T4 fault_va exact");
        CHECK(vcpu->regs_ptr()->x[1] == 0x1122334455667788ULL, "T4 RBX survived redirect intact!");
        c->mmu_mode = 1u;
        std::printf("  PASS T4: TTBR1 PML4[508] EL1 direct + EL0 isolation & GPR preservation\n");
    }

    /* ---- Test 5: Read-Only PTE, Read-Only ROM, MMIO, Unmapped VA, Reserved PML4 ---- */
    {
        /* 5a: RO Guest PTE write -> PF_ABORT */
        vcpu->regs_ptr()->x[0] = 0x5555ULL;
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, 0x104000ULL, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_ABORT, "T5a RO PTE");
        CHECK(vcpu->regs_ptr()->x[1] == 0x8877665544332211ULL, "T5a RBX intact");

        /* 5b: Readonly ROM region: read OK, write -> PF_RO_RAM */
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x304100ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0xCAFEBABE12345678ULL,
              "T5b ROM read OK");
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, 0x304100ULL, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_RO_RAM,
              "T5b ROM write -> PF_RO_RAM");

        /* 5c: MMIO PA -> PF_MMIO (not shadow-mapped) */
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x300000ULL, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_MMIO,
              "T5c MMIO -> PF_MMIO");

        /* 5d: Reserved PML4[256] write attempt -> PF_RESERVED (JIT code hardware-protected!) */
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, HWMMU_JIT_VA_BASE, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_RESERVED,
              "T5d write to JIT PML4[256] blocked!");
        std::printf("  PASS T5: RO PTE / ROM write / MMIO / JIT-RO protection via HwMmuExTable\n");
    }

    /* ---- Test 6: TBI Non-Canonical Pointer -> Ring-0 #GP(0) -> HwMmuExTable ---- */
    {
        const uint64_t tagged_va = 0x0400000000100000ULL; /* top byte 0x04 -> non-canonical! */
        uint64_t gp_before = c->stat_gp_redirect;
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, tagged_va, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT, "T6 TBI #GP redirected to cold abort");
        CHECK(c->fault_kind == HWMMU_FAULT_GP_TBI, "T6 fault_kind == GP_TBI");
        CHECK(c->stat_gp_redirect == gp_before + 1ULL, "T6 stat_gp_redirect incremented");
        CHECK(vcpu->regs_ptr()->x[1] == 0x1122334455667788ULL, "T6 RBX intact across #GP");
        std::printf("  PASS T6: TBI non-canonical #GP(0) -> HwMmuExTable redirect\n");
    }

    /* ---- Test 7: Apple SPRR + GXF + PCID NOFLUSH Switching + PAN ---- */
    {
        /* For PA_A (ap_ro=0, ap_user=0, uxn=0, pxn=0) -> sprr_idx = 0 (bits [3:0] of SPRR_UPERM).
         * View A (unguarded): attr=0x3 (RW in unguarded, no-access in guarded)
         * View B (unguarded): attr=0x2 (RO in unguarded)
         * View C (guarded):   attr=0xC (bits[3:2]=3 -> RW in guarded, bits[1:0]=0 -> no-access in unguarded) */
        c->sprr_config_el1 = 1ULL;
        c->guarded_el1 = 0;
        c->sprr_uperm_el1 = 0x3ULL; /* View A: RW */
        vcpu->regs_ptr()->x[0] = 0x12340000ABCDULL;
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL, "T7 SPRR View A write OK");

        /* Switch to View B (RO): write MUST abort, read MUST succeed! */
        c->sprr_uperm_el1 = 0x2ULL; /* View B: RO */
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_ABORT,
              "T7 SPRR View B write blocked");
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0x12340000ABCDULL,
              "T7 SPRR View B read OK");

        /* Switch back to View A via Ring-3 INT 0x80 SYS_SWITCH_VIEW: 0 new #PFs (PCID cached!) */
        c->sprr_uperm_el1 = 0x3ULL;
        uint64_t pf_before = c->stat_pf_total;
        uint64_t pcid_sw_before = c->stat_pcid_switches;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + switch_and_read_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0x12340000ABCDULL,
              "T7 PCID NOFLUSH switch back to View A OK");
        CHECK(c->stat_pf_total == pf_before, "T7 View A PCID shadow root stayed warm (0 #PF)!");
        CHECK(c->stat_pcid_switches > pcid_sw_before, "T7 PCID switch counted");

        /* GXF View C: unguarded denied, guarded allowed */
        c->sprr_uperm_el1 = 0xCULL;
        c->guarded_el1 = 0;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_ABORT,
              "T7 GXF unguarded denied");
        c->guarded_el1 = 1;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0x12340000ABCDULL,
              "T7 GXF guarded allowed");

        /* PAN check (with SPRR off): EL1 PAN=1 blocks access to AP_USER page 0x200000 */
        c->sprr_config_el1 = 0;
        c->guarded_el1 = 0;
        write_ram64(ram, kRamBase, pa_u, 0x9999ULL);
        c->pstate = 0x3c5u; /* PAN=0 */
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x200000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0x9999ULL, "T7 PAN=0 read OK");
        c->pstate = 0x3c5u | (1u << 22); /* PAN=1 */
        c->mmu_mode = 2u;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x200000ULL, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_ABORT,
              "T7 PAN=1 blocks EL1 access to AP_USER page");
        c->pstate = 0x3c5u;
        c->mmu_mode = 1u;
        std::printf("  PASS T7: Apple SPRR + GXF + PCID NOFLUSH + PAN\n");
    }

    /* ---- Test 8: Selective TLBI VAE1 (INVPCID type 0) & ASIDE1 (INVPCID type 1) ---- */
    {
        /* Remap VA 0x100000 from pa_a to pa_b, issue TLBI VAE1, verify new value visible! */
        write_ram64(ram, kRamBase, pa_b, 0xBEEF0000BEEFULL);
        pt.map_16k(ttbr0_root, 0x100000ULL, pa_b, false, false);
        uint64_t inv_before = c->stat_invpcid_ops;
        vcpu->queue_tlbi_va(0x100000ULL, 14u, 1u, false);
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0xBEEF0000BEEFULL,
              "T8 TLBI VAE1 observed new PA");
        CHECK(c->stat_invpcid_ops > inv_before, "T8 INVPCID executed");

        /* Remap back to pa_a and test TLBI ASIDE1 */
        write_ram64(ram, kRamBase, pa_a, 0xAAAA111122223333ULL);
        pt.map_16k(ttbr0_root, 0x100000ULL, pa_a, false, false);
        vcpu->queue_tlbi_asid(1u);
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0xAAAA111122223333ULL,
              "T8 TLBI ASIDE1 observed new PA");
        std::printf("  PASS T8: Selective TLBI VAE1 & ASIDE1 (INVPCID type 0/1)\n");
    }

    /* ---- Test 9: Exclusive Monitor Write-Protection (PTE_EXCL_WP) ---- */
    {
        /* Ensure 0x100000 -> pa_a is mapped RW first */
        vcpu->regs_ptr()->x[0] = 0x7777ULL;
        uint64_t r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL, "T9 pre-WP write OK");

        /* Arm write-protect on pa_a */
        vm->add_excl_wp_page(pa_a);
        vcpu->queue_excl_wp_pa(pa_a);
        /* Read must STILL succeed with 0 faults! */
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && vcpu->regs_ptr()->x[0] == 0x7777ULL, "T9 WP read OK");
        /* Write must trap with HWMMU_FAULT_PF_EXCL_WP! */
        vcpu->regs_ptr()->x[0] = 0x8888ULL;
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_COLD_ABORT && c->fault_kind == HWMMU_FAULT_PF_EXCL_WP,
              "T9 WP write trapped with PF_EXCL_WP");
        /* Clear WP, invalidate VA, write succeeds again */
        vm->remove_excl_wp_page(pa_a);
        vcpu->queue_tlbi_va(0x100000ULL, 14u, 1u, true);
        r = vcpu->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, 0x100000ULL, &err);
        CHECK(r == HWMMU_EXIT_NORMAL && read_ram64(ram, kRamBase, pa_a) == 0x8888ULL,
              "T9 post-clear write OK");
        std::printf("  PASS T9: Exclusive monitor shadow PTE write-protection\n");
    }

    /* ---- Test 10: 4-vCPU Concurrent #PF + PCID + TLBI Stress Test ---- */
    {
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        /* Create 3 extra vCPUs (slots 1..3) sharing the same KvmVm! */
        std::unique_ptr<KvmVcpu> extra[3];
        for (unsigned i = 0; i < 3; ++i) {
            extra[i] = KvmVcpu::create(vm, i + 1, &err);
            CHECK(extra[i] != nullptr, ("T10 create extra vCPU: " + err).c_str());
        }
        KvmVcpu *all_vcpus[4] = {vcpu.get(), extra[0].get(), extra[1].get(), extra[2].get()};
        for (unsigned tid = 0; tid < 4; ++tid) {
            threads.emplace_back([&, tid]() {
                KvmVcpu *vc = all_vcpus[tid];
                KvmVcpuCtrl *cc = vc->ctrl();
                cc->sctlr_el1 = 1ULL;
                cc->tcr_el1 = kTcr16K;
                cc->ttbr0_el1 = (1ULL << 48) | ttbr0_root;
                cc->ttbr1_el1 = (2ULL << 48) | ttbr1_root;
                cc->mmu_mode = 1u;
                cc->pstate = 0x3c5u;
                cc->sprr_config_el1 = 0;
                std::string terr;
                for (unsigned iter = 0; iter < 500; ++iter) {
                    /* Alternate between 16K page, 32M block, TTBR1 kernel VA, and periodic TLBI */
                    if ((iter & 63u) == 0)
                        vc->queue_tlbi_va(0x100000ULL, 14u, 1u, false);
                    uint64_t val = 0x10000ULL * tid + iter;
                    vc->regs_ptr()->x[0] = val;
                    uint64_t va = 0x100000ULL + 0x100ULL + tid * 8ULL;
                    if (vc->run_ring3(HWMMU_JIT_VA_BASE + write_fn_off, va, &terr) !=
                        HWMMU_EXIT_NORMAL) {
                        failures.fetch_add(1);
                        return;
                    }
                    if (vc->run_ring3(HWMMU_JIT_VA_BASE + read_fn_off, va, &terr) !=
                            HWMMU_EXIT_NORMAL ||
                        vc->regs_ptr()->x[0] != val) {
                        failures.fetch_add(1);
                        return;
                    }
                    if (vc->run_ring3(HWMMU_JIT_VA_BASE + read32m_fn_off, 0x40000000ULL, &terr) !=
                            HWMMU_EXIT_NORMAL ||
                        vc->regs_ptr()->x[0] != 136ULL) {
                        failures.fetch_add(1);
                        return;
                    }
                }
            });
        }
        for (auto &t : threads)
            t.join();
        CHECK(failures.load() == 0, "T10 4-vCPU concurrent #PF stress failed");
        std::printf("  PASS T10: 4-vCPU concurrent #PF + 32M hugepage + TLBI stress (2000 iters)\n");
    }

    std::printf("p2_hwmmu_unit_test: ALL 10 TESTS PASSED (pf=%" PRIu64 " 4k=%" PRIu64
                " 2m=%" PRIu64 " redir_pf=%" PRIu64 " redir_gp=%" PRIu64 " pcid_sw=%" PRIu64
                " invpcid=%" PRIu64 ")\n",
                c->stat_pf_total, c->stat_pf_filled_4k, c->stat_pf_filled_2m, c->stat_pf_redirect,
                c->stat_gp_redirect, c->stat_pcid_switches, c->stat_invpcid_ops);

    ::munmap(jit, kJitSize);
    ::munmap(rom, kRomSize);
    ::munmap(ram, kRamSize);
    return 0;
}
