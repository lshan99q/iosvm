// SPDX-License-Identifier: MIT
/*
 * kvm_vcpu.h — Per-vCPU KVM execution & Shadow MMU interface for xlt-hwmmu (M9).
 */
#ifndef XLT_HWMMU_KVM_VCPU_H
#define XLT_HWMMU_KVM_VCPU_H

#include "kvm_vm.h"

#include <cstdint>
#include <memory>
#include <string>

struct kvm_run;

namespace xlt
{
namespace hwmmu
{

class KvmVcpu
{
  public:
    ~KvmVcpu();
    KvmVcpu(const KvmVcpu &) = delete;
    KvmVcpu &operator=(const KvmVcpu &) = delete;

    static std::unique_ptr<KvmVcpu> create(std::shared_ptr<KvmVm> vm, unsigned preferred_id,
                                           std::string *error = nullptr);

    unsigned slot_id() const noexcept { return slot_id_; }
    const std::shared_ptr<KvmVm> &vm() const noexcept { return vm_; }

    /* Direct host pointers into this vCPU's 2 MiB KvmVcpuShared slab. */
    CpuRegs *regs_ptr() const noexcept
    {
        return reinterpret_cast<CpuRegs *>(shared_base_ + HWMMU_OFF_CPU_REGS);
    }
    KvmVcpuCtrl *ctrl() const noexcept
    {
        return reinterpret_cast<KvmVcpuCtrl *>(shared_base_ + HWMMU_OFF_CTRL);
    }
    uint8_t *chain_state_raw() const noexcept { return shared_base_ + HWMMU_OFF_CHAIN_STATE; }
    uint8_t *compact_l1_raw() const noexcept { return shared_base_ + HWMMU_OFF_COMPACT_L1; }
    uint8_t *shared_code_raw() const noexcept { return shared_base_ + HWMMU_OFF_SHARED_CODE; }

    /* Queue shadow MMU invalidations (drained by Ring-0 on next run_ring3). */
    void queue_tlbi_full();
    void queue_tlbi_va(uint64_t va, unsigned page_shift, uint16_t asid, bool all_asids);
    void queue_tlbi_asid(uint16_t asid);
    void queue_tlbi_range(uint64_t va, unsigned page_shift, uint32_t count, uint16_t asid,
                          bool all_asids);
    void queue_excl_wp_pa(uint64_t pa_page);

    /* Enter KVM Ring-3 at `entry_rip_kvm` (in PML4[256]) with R15 = HWMMU_VCPU_SHARED_VA
     * and RSI = arg0. Returns KvmVcpuCtrl::exit_reason (or HWMMU_EXIT_FATAL on KVM error). */
    uint64_t run_ring3(uint64_t entry_rip_kvm, uint64_t arg0 = 0, std::string *error = nullptr);

    /* Query the guest's current TSC (KVM guest clock domain) via KVM_GET_MSRS.
     * Returns false if the ioctl is unavailable. */
    bool read_guest_tsc(uint64_t *out);

  private:
    KvmVcpu() = default;
    bool init_boot_page_tables(std::string *error);
    bool init_cpuid_and_sregs(std::string *error);

    std::shared_ptr<KvmVm> vm_;
    unsigned slot_id_ = 0;
    int vcpu_fd_ = -1;
    struct kvm_run *run_ = nullptr;
    size_t run_mmap_size_ = 0;
    uint8_t *shared_base_ = nullptr;
    uint8_t *shadow_pt_base_ = nullptr;
};

} // namespace hwmmu
} // namespace xlt

#endif /* XLT_HWMMU_KVM_VCPU_H */
