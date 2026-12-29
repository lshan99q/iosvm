#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace xlt {

struct DirectJitResult {
    void *code = nullptr;
    void *fast_code = nullptr;
    size_t size = 0;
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
