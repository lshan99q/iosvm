// SPDX-License-Identifier: MIT
/*
 * libxlt_c.cpp — C ABI bridge over xlt::LibXlt for QEMU and other C hosts.
 */
#include "libxlt_c.h"

#include "p2.h"

#include "libxlt.h"

#include <cstring>
#include <memory>
#include <new>
#include <string>

static_assert(sizeof(xlt_cpu_regs) == sizeof(xlt::CpuRegs), "xlt_cpu_regs must match xlt::CpuRegs");
static_assert(offsetof(xlt_cpu_regs, sp) == offsetof(xlt::CpuRegs, sp), "xlt_cpu_regs.sp offset");
static_assert(offsetof(xlt_cpu_regs, pc) == offsetof(xlt::CpuRegs, pc), "xlt_cpu_regs.pc offset");
static_assert(offsetof(xlt_cpu_regs, nzcv) == offsetof(xlt::CpuRegs, nzcv),
              "xlt_cpu_regs.nzcv offset");
static_assert(offsetof(xlt_cpu_regs, v) == offsetof(xlt::CpuRegs, v), "xlt_cpu_regs.v offset");
static_assert(sizeof(((xlt_cpu_regs *)0)->v) == sizeof(xlt::CpuRegs::v), "xlt_cpu_regs.v size");

struct xlt_engine {
    xlt_host_ops cops{};
    xlt::HostOps ops{};
    std::unique_ptr<xlt::LibXlt> lib;
};

namespace
{

void copy_error(char *error, size_t error_size, const std::string &message)
{
    if (error == nullptr || error_size == 0) {
        return;
    }
    std::strncpy(error, message.c_str(), error_size - 1);
    error[error_size - 1] = '\0';
}

xlt::CpuRegs *as_cpp(xlt_cpu_regs *regs)
{
    return reinterpret_cast<xlt::CpuRegs *>(regs);
}

xlt_cpu_regs *as_c(xlt::CpuRegs *regs)
{
    return reinterpret_cast<xlt_cpu_regs *>(regs);
}

uint64_t bridge_read(void *opaque, uint64_t addr, unsigned size)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.read_mem(engine->cops.opaque, addr, size);
}

void bridge_write(void *opaque, uint64_t addr, uint64_t value, unsigned size)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    engine->cops.write_mem(engine->cops.opaque, addr, value, size);
}

uint64_t bridge_read_sysreg(void *opaque, uint32_t reg)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.read_sysreg(engine->cops.opaque, reg);
}

void bridge_write_sysreg(void *opaque, uint32_t reg, uint64_t value)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    engine->cops.write_sysreg(engine->cops.opaque, reg, value);
}

void bridge_semihost(void *opaque, xlt::CpuRegs *regs)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    engine->cops.semihost(engine->cops.opaque, as_c(regs));
}

void bridge_hvc(void *opaque, xlt::CpuRegs *regs, uint32_t imm)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    engine->cops.hvc(engine->cops.opaque, as_c(regs), imm);
}

uint64_t bridge_cntfrq(void *opaque)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.cntfrq(engine->cops.opaque);
}

uint64_t bridge_cntvct(void *opaque)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.cntvct(engine->cops.opaque);
}

bool bridge_icc_read(void *opaque, uint32_t reg, uint64_t *value)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.icc_read(engine->cops.opaque, reg, value) != 0;
}

bool bridge_icc_write(void *opaque, uint32_t reg, uint64_t value)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.icc_write(engine->cops.opaque, reg, value) != 0;
}

bool bridge_timer_read(void *opaque, uint32_t reg, uint64_t *value)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.timer_read(engine->cops.opaque, reg, value) != 0;
}

bool bridge_timer_write(void *opaque, uint32_t reg, uint64_t value)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.timer_write(engine->cops.opaque, reg, value) != 0;
}

int bridge_sysreg_trap(void *opaque, uint32_t reg, int is_write, uint64_t pc, int el)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.sysreg_trap(engine->cops.opaque, reg, is_write, pc, el);
}

void bridge_psci_shutdown(void *opaque, int reset)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    engine->cops.psci_shutdown(engine->cops.opaque, reset);
}

int bridge_psci_cpu_on(void *opaque, unsigned cpu, uint64_t entry, uint64_t context)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.psci_cpu_on(engine->cops.opaque, cpu, entry, context);
}

int bridge_psci_affinity_info(void *opaque, unsigned cpu)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    return engine->cops.psci_affinity_info(engine->cops.opaque, cpu);
}

void bridge_fatal(void *opaque, const char *message, int exit_code)
{
    auto *engine = static_cast<xlt_engine *>(opaque);
    engine->cops.fatal(engine->cops.opaque, message, exit_code);
}

} // namespace

extern "C" xlt_engine *xlt_engine_create(const xlt_host_ops *ops)
{
    if (ops == nullptr) {
        return nullptr;
    }
    auto *engine = new (std::nothrow) xlt_engine;
    if (engine == nullptr) {
        return nullptr;
    }
    engine->cops = *ops;
    engine->ops.opaque = engine;
    engine->ops.ram = ops->ram;
    engine->ops.ram_base = ops->ram_base;
    engine->ops.ram_size = ops->ram_size;
    engine->ops.read_mem = ops->read_mem != nullptr ? bridge_read : nullptr;
    engine->ops.write_mem = ops->write_mem != nullptr ? bridge_write : nullptr;
    engine->ops.read_sysreg = ops->read_sysreg != nullptr ? bridge_read_sysreg : nullptr;
    engine->ops.write_sysreg = ops->write_sysreg != nullptr ? bridge_write_sysreg : nullptr;
    engine->ops.semihost = ops->semihost != nullptr ? bridge_semihost : nullptr;
    engine->ops.hvc = ops->hvc != nullptr ? bridge_hvc : nullptr;
    engine->ops.cntvct = ops->cntvct != nullptr ? bridge_cntvct : nullptr;
    engine->ops.cntfrq = ops->cntfrq != nullptr ? bridge_cntfrq : nullptr;
    engine->ops.psci_cpu_on = ops->psci_cpu_on != nullptr ? bridge_psci_cpu_on : nullptr;
    engine->ops.psci_affinity_info =
        ops->psci_affinity_info != nullptr ? bridge_psci_affinity_info : nullptr;
    engine->ops.psci_shutdown = ops->psci_shutdown != nullptr ? bridge_psci_shutdown : nullptr;
    engine->ops.icc_read = ops->icc_read != nullptr ? bridge_icc_read : nullptr;
    engine->ops.icc_write = ops->icc_write != nullptr ? bridge_icc_write : nullptr;
    engine->ops.timer_read = ops->timer_read != nullptr ? bridge_timer_read : nullptr;
    engine->ops.timer_write = ops->timer_write != nullptr ? bridge_timer_write : nullptr;
    engine->ops.sysreg_trap = ops->sysreg_trap != nullptr ? bridge_sysreg_trap : nullptr;
    engine->ops.host_owns_signals = ops->install_signal_handlers == 0;
    engine->ops.fatal = bridge_fatal;
    static_assert(sizeof(xlt_mmio_region) == sizeof(xlt::HostOps::MmioRegion),
                  "xlt_mmio_region must match xlt::HostOps::MmioRegion");
    engine->ops.mmio_regions =
        reinterpret_cast<const xlt::HostOps::MmioRegion *>(ops->mmio_regions);
    engine->ops.mmio_region_count = ops->mmio_regions != nullptr ? ops->mmio_region_count : 0;
    engine->ops.external_gic = ops->external_gic != 0;
    static_assert(sizeof(xlt_ram_region) == sizeof(xlt::HostOps::RamRegion),
                  "xlt_ram_region must match xlt::HostOps::RamRegion");
    static_assert(offsetof(xlt_ram_region, exec) == offsetof(xlt::HostOps::RamRegion, exec),
                  "xlt_ram_region layout must match xlt::HostOps::RamRegion");
    static_assert(offsetof(xlt_ram_region, readonly) ==
                      offsetof(xlt::HostOps::RamRegion, readonly),
                  "xlt_ram_region.readonly must sit at the same offset in both layouts");
    static_assert(offsetof(xlt_ram_region, readonly) == 28,
                  "xlt_ram_region.readonly is the 32-bit flag at byte 28 of the C ABI struct");
    /* M1.21: the C and C++ structs are layout-identical (asserted above), so the pointer can
     * be reinterpreted; copy is not possible (the engine keeps the host's region list). */
    engine->ops.ram_regions = reinterpret_cast<const xlt::HostOps::RamRegion *>(ops->ram_regions);
    engine->ops.ram_region_count = ops->ram_regions != nullptr ? ops->ram_region_count : 0;
    return engine;
}

extern "C" void xlt_engine_destroy(xlt_engine *engine)
{
    delete engine;
}

extern "C" int xlt_engine_init(xlt_engine *engine, char *error, size_t error_size)
{
    if (engine == nullptr) {
        copy_error(error, error_size, "xlt: null engine");
        return -1;
    }
    engine->lib = std::make_unique<xlt::LibXlt>(engine->ops);
    std::string message;
    if (!engine->lib->init(&message)) {
        copy_error(error, error_size, message);
        return -1;
    }
    return 0;
}

extern "C" xlt_block_fn xlt_engine_get(xlt_engine *engine, uint64_t pc, char *error,
                                       size_t error_size)
{
    if (engine == nullptr || engine->lib == nullptr) {
        copy_error(error, error_size, "xlt: engine not initialised");
        return nullptr;
    }
    std::string message;
    uint64_t instructions = 0;
    xlt::BlockFn block = engine->lib->get(pc, &instructions, &message);
    if (block == nullptr) {
        copy_error(error, error_size, message);
    }
    return reinterpret_cast<xlt_block_fn>(block);
}

extern "C" int xlt_engine_run(xlt_engine *engine, xlt_cpu_regs *regs, uint64_t max_instructions,
                              char *error, size_t error_size)
{
    if (engine == nullptr || engine->lib == nullptr || regs == nullptr) {
        copy_error(error, error_size, "xlt: engine not initialised");
        return -1;
    }
    std::string message;
    int rc = engine->lib->run(as_cpp(regs), max_instructions, false, nullptr, &message);
    if (rc != 0) {
        copy_error(error, error_size, message);
    }
    return rc;
}

extern "C" int xlt_engine_add_vcpu(xlt_engine *engine, xlt_cpu_regs *regs)
{
    if (engine == nullptr || engine->lib == nullptr || regs == nullptr) {
        return -1;
    }
    return engine->lib->add_vcpu(as_cpp(regs));
}

extern "C" int xlt_engine_run_vcpu(xlt_engine *engine, unsigned index, uint64_t max_instructions,
                                   int *reason, char *error, size_t error_size)
{
    if (engine == nullptr || engine->lib == nullptr) {
        copy_error(error, error_size, "xlt: engine not initialised");
        return -1;
    }
    std::string message;
    int slice_reason = 0;
    int rc = engine->lib->run_vcpu(index, max_instructions, &slice_reason, &message);
    if (rc != 0) {
        copy_error(error, error_size, message);
    }
    if (reason != nullptr) {
        *reason = slice_reason;
    }
    return rc;
}

extern "C" int xlt_engine_reset_vcpu(xlt_engine *engine, unsigned index)
{
    if (engine == nullptr || engine->lib == nullptr) {
        return -1;
    }
    return engine->lib->reset_vcpu(index);
}

extern "C" void xlt_engine_set_vcpu_index(xlt_engine *engine, unsigned index, unsigned count)
{
    if (engine == nullptr || engine->lib == nullptr) {
        return;
    }
    engine->lib->set_vcpu_index(index, count);
}

extern "C" void xlt_engine_set_mpidr_affinity(xlt_engine *engine, uint64_t affinity)
{
    if (engine == nullptr || engine->lib == nullptr) {
        return;
    }
    engine->lib->set_mpidr_affinity(affinity);
}

extern "C" void xlt_engine_clear_mpidr_affinity(xlt_engine *engine)
{
    if (engine == nullptr || engine->lib == nullptr) {
        return;
    }
    engine->lib->clear_mpidr_affinity();
}

extern "C" int xlt_engine_stop_vcpu(xlt_engine *engine, unsigned index)
{
    if (engine == nullptr || engine->lib == nullptr) {
        return -1;
    }
    return engine->lib->stop_vcpu(index);
}

extern "C" uint64_t xlt_engine_kernel_anchor(xlt_engine *engine)
{
    if (engine == nullptr || engine->lib == nullptr) {
        return 0;
    }
    return engine->lib->kernel_anchor();
}

extern "C" void xlt_engine_set_kernel_entry(xlt_engine *engine, uint64_t entry_pc)
{
    if (engine == nullptr || engine->lib == nullptr) {
        return;
    }
    engine->lib->set_kernel_entry(entry_pc);
}

extern "C" int xlt_engine_read_sysreg(xlt_engine *engine, uint32_t reg, uint64_t *value)
{
    if (engine == nullptr || engine->lib == nullptr || value == nullptr)
        return 0;
    return engine->lib->sysreg_read(0, reg, value) ? 1 : 0;
}

extern "C" int xlt_engine_read_guest(xlt_engine *engine, uint64_t va, uint8_t *buf,
                                     uint32_t len)
{
    if (engine == nullptr || engine->lib == nullptr || (buf == nullptr && len != 0))
        return 0;
    return engine->lib->read_guest_bytes(0, va, buf, len) ? 1 : 0;
}

extern "C" void xlt_engine_set_id_regs(xlt_engine *engine, const uint64_t *regs, unsigned n)
{
    if (engine == nullptr || engine->lib == nullptr || regs == nullptr || n != XLT_ID_REG_COUNT)
        return;
    engine->lib->set_id_regs(regs, n);
}

extern "C" void xlt_engine_set_irq(xlt_engine *engine, unsigned intid, int level)
{
    if (engine != nullptr && engine->lib != nullptr) {
        engine->lib->set_irq_all(intid, level != 0);
    } else {
        xlt::p2_set_irq(intid, level != 0);
    }
}

extern "C" void xlt_engine_set_irq_level(xlt_engine *engine, int fiq, int level)
{
    /* External GIC only: with the embedded controller the lines belong to the GIC model, so
     * a host-provided level would be a configuration error rather than an interrupt. */
    if (engine == nullptr || engine->lib == nullptr || engine->ops.external_gic == 0) {
        return;
    }
    engine->lib->set_irq_level(fiq != 0, level != 0);
}

extern "C" void xlt_engine_request_halt(xlt_engine *engine)
{
    if (engine != nullptr && engine->lib != nullptr) {
        engine->lib->request_halt();
    }
}

extern "C" int xlt_engine_halt_requested(const xlt_engine *engine)
{
    return engine != nullptr && engine->lib != nullptr && engine->lib->halt_requested() ? 1 : 0;
}

extern "C" void xlt_engine_kick(xlt_engine *engine, unsigned index)
{
    if (engine != nullptr && engine->lib != nullptr) {
        engine->lib->kick(index);
    }
}

extern "C" void xlt_engine_set_isolated_engines(int isolated)
{
    /* Process-wide switch read by the engine constructor.  Set it before creating engines:
     * an engine already in the registry keeps its cooperative behaviour. */
    static bool latched = false;
    if (latched) {
        return;
    }
    if (isolated) {
        xlt::p2_set_isolated_engines(true);
        latched = true;
    }
}

extern "C" void xlt_request_halt(void)
{
    xlt::request_halt();
}

extern "C" uint64_t xlt_engine_dispatches(const xlt_engine *engine)
{
    return engine != nullptr && engine->lib != nullptr ? engine->lib->dispatches() : 0;
}

extern "C" uint64_t xlt_engine_translate_ns(const xlt_engine *engine)
{
    return engine != nullptr && engine->lib != nullptr ? engine->lib->translate_ns() : 0;
}

extern "C" uint64_t xlt_engine_opt_jit_ns(const xlt_engine *engine)
{
    return engine != nullptr && engine->lib != nullptr ? engine->lib->opt_jit_ns() : 0;
}

extern "C" uint64_t xlt_engine_wall_ns(const xlt_engine *engine)
{
    return engine != nullptr && engine->lib != nullptr ? engine->lib->wall_ns() : 0;
}
