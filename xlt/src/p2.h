// SPDX-License-Identifier: MIT
/*
 * p2.h — stage-1 MMU and synchronous exception support for the P2 engine.
 *
 * This is deliberately a separate execution path from the flat JIT used by M1: when
 * SCTLR_EL1.M is set the engine interprets guest instructions using the same neutral decoder and
 * routes every fetch and data access through the page-table walker. Flat-RAM blocks keep using the
 * JIT and are entered again as soon as M is cleared.
 */
#ifndef XLT_P2_H
#define XLT_P2_H

#include "libxlt.h"

#include <cstdint>
#include <memory>
#include <string>

namespace xlt
{

class P2Engine
{
  public:
    P2Engine(const HostOps *host, CpuRegs *regs);
    ~P2Engine();
    P2Engine(const P2Engine &) = delete;
    P2Engine &operator=(const P2Engine &) = delete;

    bool enabled() const;
    void activate();
    bool mmu_on() const;

    /* MMU-aware helpers used by the JIT path while SCTLR_EL1.M=1. */
    bool mmu_read(uint64_t address, unsigned size, uint64_t pc, uint64_t *value);
    bool mmu_write(uint64_t address, unsigned size, uint64_t pc, uint64_t value);
    bool mmu_fetch(uint64_t pc, uint32_t *word);
    uint64_t epoch() const;

    /* Execute until halted or until SCTLR_EL1.M is cleared. Returns 0, or -1 with error set. */
    int run(uint64_t max_instructions, uint64_t *executed, std::string *error);

    /* System-register model shared with the JIT path through the xlt_sysreg_* trampolines. */
    bool sysreg_read(uint32_t reg, uint64_t *value) const;
    bool sysreg_write(uint32_t reg, uint64_t value);
    bool pstate_write(uint32_t pstate, uint64_t immediate);
    void sp_write(uint64_t value);
    void fpsr_or(uint32_t value);

    /* Used by the ERET trap helper from generated code. */
    void eret();

    /* GIC MMIO intercepted on the flat JIT path (MMU off) as well as in the interpreter. */
    bool mmio_read(uint64_t addr, unsigned size, uint64_t *value) const;
    bool mmio_write(uint64_t addr, unsigned size, uint64_t value);

    /* Device IRQ input: level-sensitive INTID injection from the machine model. */
    bool set_irq(unsigned intid, bool level);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/* Process-wide hooks called by libxlt.cpp. The engine is single-threaded in this milestone. */
bool p2_sysreg_read(uint32_t reg, uint64_t *value);
bool p2_sysreg_write(uint32_t reg, uint64_t value);
bool p2_pstate_write(uint32_t pstate, uint64_t immediate);
void p2_sp_write(uint64_t value);
void p2_fpsr_or(uint32_t value);
bool p2_mmio_read(uint64_t addr, unsigned size, uint64_t *value);
bool p2_mmio_write(uint64_t addr, unsigned size, uint64_t value);
bool p2_set_irq(unsigned intid, bool level);

} // namespace xlt

#endif /* XLT_P2_H */
