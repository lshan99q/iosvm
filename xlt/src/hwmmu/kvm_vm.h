// SPDX-License-Identifier: MIT
/*
 * kvm_vm.h — Host-side KVM VM manager for xlt-hwmmu (M9).
 *
 * Manages /dev/kvm VM lifetime, zero-copy KVM_SET_USER_MEMORY_REGION mapping of
 * QEMU Guest RAM regions and DualArenaSegment, embedded Ring-0 monitor image,
 * sorted HwMmuExTable, shadow page-table pool, and per-vCPU KvmVcpuShared slabs.
 */
#ifndef XLT_HWMMU_KVM_VM_H
#define XLT_HWMMU_KVM_VM_H

#include "hwmmu_abi.h"
#include "../libxlt.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace xlt
{
namespace hwmmu
{

struct KvmRamSlice {
    uint64_t guest_pa = 0;
    uint64_t size = 0;
    void    *host_ptr = nullptr;
    bool     readonly = false;
    bool     exec = true;
};

class KvmVm
{
  public:
    ~KvmVm();
    KvmVm(const KvmVm &) = delete;
    KvmVm &operator=(const KvmVm &) = delete;

    /* Create a new KVM VM mapping `ram_slices` (zero-copy) and optional JIT arena
     * `[jit_host_base, jit_host_base + jit_size)` at HWMMU_JIT_VA_BASE. */
    static std::shared_ptr<KvmVm> create(const std::vector<KvmRamSlice> &ram_slices,
                                         void *jit_host_base, size_t jit_size,
                                         std::string *error = nullptr);

    /* Shared process-wide VM lookup keyed by primary RAM backing pointer + size,
     * so all 8 QEMU AP vCPUs share 1 KVM VM / 1 EPT / 1 ExTable while isolated unit
     * tests automatically get distinct KVM VMs. */
    static std::shared_ptr<KvmVm> get_or_create_shared(const HostOps &host,
                                                       void *jit_host_base, size_t jit_size,
                                                       std::string *error = nullptr);

    int kvm_fd() const noexcept { return kvm_fd_; }
    int vm_fd() const noexcept { return vm_fd_; }

    uint8_t *vcpu_shared_host(unsigned vcpu_id) const noexcept;
    uint8_t *shadow_pt_host(unsigned vcpu_id) const noexcept;
    KvmVmGlobal *global_host() const noexcept { return reinterpret_cast<KvmVmGlobal *>(global_mem_); }
    HwMmuExEntry *extable_host() const noexcept { return reinterpret_cast<HwMmuExEntry *>(extable_mem_); }

    void *jit_host_base() const noexcept { return jit_host_base_; }
    size_t jit_size() const noexcept { return jit_size_; }

    /* Convert a host pointer inside the mapped JIT arena to KVM Ring-3 VA (PML4[256]). */
    uint64_t jit_host_to_kvm_va(const void *host_ptr) const noexcept;

    /* Register sorted exception-table entries (merges/appends maintaining ascending
     * hot_rip_off order and atomically publishes global->ex_table_count). */
    bool register_ex_entries(const HwMmuExEntry *entries, size_t count);
    bool register_ex_entry(uint32_t hot_rip_off, uint32_t cold_stub_off);
    void clear_ex_table();

    /* Manage global write-protected physical 4K pages for exclusive monitor (LDXR). */
    void add_excl_wp_page(uint64_t pa_page);
    void remove_excl_wp_page(uint64_t pa_page);
    void clear_excl_wp_pages();

    /* Allocate a unique vCPU slot index in [0 .. HWMMU_MAX_VCPUS-1]. */
    int alloc_vcpu_slot(unsigned preferred_id);
    void free_vcpu_slot(unsigned slot);

  private:
    KvmVm() = default;

    int kvm_fd_ = -1;
    int vm_fd_ = -1;

    void *jit_host_base_ = nullptr;
    size_t jit_size_ = 0;

    void *monitor_mem_ = nullptr;
    void *global_mem_ = nullptr;
    void *extable_mem_ = nullptr;
    void *vcpu_shared_mem_ = nullptr;
    void *shadow_pt_mem_ = nullptr;

    std::mutex mu_;
    uint32_t vcpu_slot_mask_ = 0;
};

/* Check if /dev/kvm is accessible and supports required capabilities. */
bool kvm_available();

} // namespace hwmmu
} // namespace xlt

#endif /* XLT_HWMMU_KVM_VM_H */
