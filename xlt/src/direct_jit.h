#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace xlt {

namespace hwmmu {
class KvmVm;
}

struct CpuRegs;

/* B1: position-independent direct_jit entry taking per-vCPU SoftTLB table pointer in RSI. */
using DirectPicFn = uint64_t (*)(CpuRegs *regs, void *tlb_table);
/* D1b: shared hot-arena trampoline entering fast_code directly (zero per-block prologue). */
using DirectFastEnterFn = uint64_t (*)(CpuRegs *regs, void *tlb_table, void *fast_code);
DirectFastEnterFn direct_jit_enter_pic_fn(unsigned mmu_mode);
/* M9.1: expose primary 1.5 GiB DualArenaSegment for zero-copy KVM_SET_USER_MEMORY_REGION. */
bool direct_jit_primary_arena(void **base_out, size_t *size_out);
/* M9.2: KVM Ring-3 entry trampoline VA in PML4[256] (HWMMU_JIT_VA_BASE + off). */
uint64_t direct_jit_hwmmu_enter_tramp_kvm_va();
bool direct_jit_hwmmu_debug_lookup(uint64_t kvm_rip, uint64_t *insn_pc, uint64_t *insn_off,
                                   uint64_t *block_off, uint64_t *block_pc);

struct DirectJitResult {
    void *code = nullptr;
    void *pic_code = nullptr;
    void *fast_code = nullptr;
    uint64_t hwmmu_fast_kvm_va = 0;
    bool is_hw_mmu = false;
    size_t size = 0;
    size_t cold_size = 0;
    uint64_t instruction_count = 0;
    uint64_t page_splits = 0;
    bool fail_vecld = false;
};

using DirectSymbolResolver = std::function<bool(const char *name, uint64_t *addr)>;

struct DirectJitParams {
    uint64_t entry_pc = 0;
    uint8_t *ram = nullptr;
    uint64_t ram_base = 0;
    uint64_t ram_size = 0;
    bool mmu_on = false;
    bool soft_tlb = false;
    bool pic_mode = false;
    bool has_chain = false;
    bool hw_mmu = false;
    hwmmu::KvmVm *hwmmu_vm = nullptr;
    uint64_t pa_page = 0;
    unsigned mmu_mode = 1;
    void *tlb_state = nullptr;
    void *tlb_table = nullptr;
    void *chain_state = nullptr;
    const uint8_t *ram_host_const = nullptr;
    int ram_region_index = -1;
    uint64_t ram_region_base = 0;
    DirectSymbolResolver resolve_symbol;
};

bool direct_jit_compile(const DirectJitParams &params, DirectJitResult *out, std::string *err);

} // namespace xlt
