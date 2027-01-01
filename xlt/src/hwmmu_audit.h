// SPDX-License-Identifier: MIT
/*
 * hwmmu_audit.h — M9.0 Phase 0 zero-overhead env-gated audit counters.
 *
 * When XLT_WFI_TIME_STATS and XLT_HWMMU_AUDIT are unset (the default), every
 * hot-path hook short-circuits on a single static bool check (zero overhead,
 * zero memory allocation).
 */
#ifndef XLT_HWMMU_AUDIT_H
#define XLT_HWMMU_AUDIT_H

#include <cstdint>

namespace xlt
{

extern bool g_hwmmu_wfi_stats_on;
extern bool g_hwmmu_audit_on;

void hwmmu_audit_init_once();

inline bool hwmmu_wfi_stats_enabled()
{
    return __builtin_expect(g_hwmmu_wfi_stats_on, 0);
}

inline bool hwmmu_audit_enabled()
{
    return __builtin_expect(g_hwmmu_audit_on, 0);
}

/* Slice timing & WFI wall-clock accounting (XLT_WFI_TIME_STATS=1). */
void hwmmu_audit_slice_enter(unsigned cpu_id, bool is_sep);
void hwmmu_audit_slice_exit(unsigned cpu_id, bool is_sep, int reason, uint64_t insns);

/* Data access TBI non-canonical pointer audit (XLT_HWMMU_AUDIT=1). */
void hwmmu_audit_data_access(unsigned cpu_id, bool is_sep, uint64_t va, uint64_t pc,
                             bool is_write, bool is_jit_slow, unsigned el);

/* Translation VA range (PML4[0..511]), granule, block & TBI audit (XLT_HWMMU_AUDIT=1). */
void hwmmu_audit_translate_ok(unsigned cpu_id, bool is_sep, uint64_t raw_va, uint64_t canon_va,
                              unsigned page_shift, int level, bool is_block, bool execute,
                              bool write, unsigned va_bits, bool sprr_on, bool gxf_on);

void hwmmu_audit_soft_tlb_fill(bool is_sep);
void hwmmu_audit_sprr_switch(bool is_sep, bool for_el0);
void hwmmu_audit_tlbi(bool is_sep, unsigned kind); /* 0=full, 1=va, 2=asid, 3=range */

} // namespace xlt

#endif /* XLT_HWMMU_AUDIT_H */
