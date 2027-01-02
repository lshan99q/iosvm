// SPDX-License-Identifier: MIT
#include "kvm_vcpu.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace xlt
{
namespace hwmmu
{

bool KvmVcpu::read_guest_tsc(uint64_t *out)
{
    if (vcpu_fd_ < 0 || out == nullptr)
        return false;
    struct {
        struct kvm_msrs hdr;
        struct kvm_msr_entry ent;
    } buf;
    std::memset(&buf, 0, sizeof(buf));
    buf.hdr.nmsrs = 1;
    buf.ent.index = 0x10u; /* MSR_IA32_TSC */
    if (::ioctl(vcpu_fd_, KVM_GET_MSRS, &buf) < 0)
        return false;
    *out = buf.ent.data;
    return true;
}

namespace
{

constexpr uint64_t kPteP  = 1ULL << 0;
constexpr uint64_t kPteRw = 1ULL << 1;
constexpr uint64_t kPteUs = 1ULL << 2;
constexpr uint64_t kPtePs = 1ULL << 7;
constexpr uint64_t kPteNx = 1ULL << 63;
constexpr uint64_t kPteAddrMask = 0x000ffffffffff000ULL;

constexpr uint64_t kCr0Pe = 1ULL << 0;
constexpr uint64_t kCr0Mp = 1ULL << 1;
constexpr uint64_t kCr0Et = 1ULL << 4;
constexpr uint64_t kCr0Ne = 1ULL << 5;
constexpr uint64_t kCr0Wp = 1ULL << 16;
constexpr uint64_t kCr0Pg = 1ULL << 31;

constexpr uint64_t kCr4Pae        = 1ULL << 5;
constexpr uint64_t kCr4Pge        = 1ULL << 7;
constexpr uint64_t kCr4Osfxsr     = 1ULL << 9;
constexpr uint64_t kCr4Osxmmexcpt = 1ULL << 10;
constexpr uint64_t kCr4Fsgsbase   = 1ULL << 16;
constexpr uint64_t kCr4Pcide      = 1ULL << 17;
constexpr uint64_t kCr4Osxsave    = 1ULL << 18;

constexpr uint64_t kEferLme = 1ULL << 8;
constexpr uint64_t kEferLma = 1ULL << 10;
constexpr uint64_t kEferNxe = 1ULL << 11;

struct BootPtBuilder {
    uint8_t *pool_host = nullptr;
    uint64_t pool_gpa = 0;
    uint32_t next_page = 1; /* page 0 is boot PML4 */
    static constexpr uint32_t kMaxBootPages = 16;

    uint64_t *page_va(uint32_t idx) const
    {
        return reinterpret_cast<uint64_t *>(pool_host + (static_cast<size_t>(idx) << 12));
    }
    uint64_t page_gpa(uint32_t idx) const
    {
        return pool_gpa + (static_cast<uint64_t>(idx) << 12);
    }
    uint64_t *gpa_to_host(uint64_t gpa) const
    {
        return reinterpret_cast<uint64_t *>(pool_host + (gpa - pool_gpa));
    }
    uint64_t alloc_page()
    {
        if (next_page >= kMaxBootPages)
            return 0;
        uint32_t idx = next_page++;
        std::memset(page_va(idx), 0, 4096);
        return page_gpa(idx);
    }

    bool map_2m(uint64_t va, uint64_t gpa, uint64_t pml_flags, uint64_t leaf_flags)
    {
        uint64_t *pml4 = page_va(0);
        unsigned i4 = static_cast<unsigned>((va >> 39) & 0x1ffu);
        unsigned i3 = static_cast<unsigned>((va >> 30) & 0x1ffu);
        unsigned i2 = static_cast<unsigned>((va >> 21) & 0x1ffu);

        if (!(pml4[i4] & kPteP)) {
            uint64_t g = alloc_page();
            if (g == 0) return false;
            pml4[i4] = g | kPteP | pml_flags;
        }
        uint64_t *pdpt = gpa_to_host(pml4[i4] & kPteAddrMask);
        if (!(pdpt[i3] & kPteP)) {
            uint64_t g = alloc_page();
            if (g == 0) return false;
            pdpt[i3] = g | kPteP | pml_flags;
        }
        uint64_t *pd = gpa_to_host(pdpt[i3] & kPteAddrMask);
        pd[i2] = (gpa & 0x000fffffffe00000ULL) | kPteP | kPtePs | leaf_flags;
        return true;
    }

    bool map_2m_range(uint64_t va_base, uint64_t gpa_base, size_t bytes, uint64_t pml_flags,
                      uint64_t leaf_flags)
    {
        size_t n = (bytes + (2ULL << 20) - 1u) >> 21;
        for (size_t i = 0; i < n; ++i) {
            if (!map_2m(va_base + (i << 21), gpa_base + (i << 21), pml_flags, leaf_flags))
                return false;
        }
        return true;
    }
};

} // namespace

KvmVcpu::~KvmVcpu()
{
    if (shared_base_ != nullptr) {
        const char *st = std::getenv("XLT_HWMMU_STATS");
        if (st != nullptr && st[0] != '\0' && std::strcmp(st, "0") != 0) {
            const KvmVcpuCtrl *c = ctrl();
            std::fprintf(stderr,
                         "[xlt-hwmmu vcpu=%u] vm_exits=%llu pf=%llu (4k=%llu 2m=%llu "
                         "redir_pf=%llu redir_gp=%llu) pcid_sw=%llu evict=%llu invpcid=%llu "
                         "pool_rst=%llu\n",
                         slot_id_, (unsigned long long)c->stat_vm_exits,
                         (unsigned long long)c->stat_pf_total,
                         (unsigned long long)c->stat_pf_filled_4k,
                         (unsigned long long)c->stat_pf_filled_2m,
                         (unsigned long long)c->stat_pf_redirect,
                         (unsigned long long)c->stat_gp_redirect,
                         (unsigned long long)c->stat_pcid_switches,
                         (unsigned long long)c->stat_pcid_evictions,
                         (unsigned long long)c->stat_invpcid_ops,
                         (unsigned long long)c->stat_pool_resets);
        }
    }
    if (run_ != nullptr && run_ != MAP_FAILED) {
        ::munmap(run_, run_mmap_size_);
        run_ = nullptr;
    }
    if (vcpu_fd_ >= 0) {
        ::close(vcpu_fd_);
        vcpu_fd_ = -1;
    }
    if (vm_) {
        vm_->free_vcpu_slot(slot_id_);
    }
}

bool KvmVcpu::init_boot_page_tables(std::string *error)
{
    const uint64_t pool_gpa =
        HWMMU_SHADOW_PT_GPA_BASE + static_cast<uint64_t>(slot_id_) * HWMMU_SHADOW_PT_PER_VCPU;
    std::memset(shadow_pt_base_, 0, 16 * 4096);

    BootPtBuilder b{shadow_pt_base_, pool_gpa, 1u};

    /* 1. PML4[256]: JIT DualArenaSegment (U/S=1, R/W=0, NX=0 — read-only executable!) */
    if (vm_->jit_size() > 0) {
        if (!b.map_2m_range(HWMMU_JIT_VA_BASE, HWMMU_JIT_GPA_BASE, vm_->jit_size(),
                            kPteUs /* RO! */, kPteUs /* RO + X */)) {
            if (error) *error = "boot PT overflow mapping JIT arena";
            return false;
        }
    }

    /* 2. PML4[257]: Per-vCPU 2 MiB KvmVcpuShared (U/S=1, R/W=1, NX=1) */
    const uint64_t vcpu_shared_gpa =
        HWMMU_VCPU_SHARED_GPA + static_cast<uint64_t>(slot_id_) * HWMMU_VCPU_SHARED_BYTES;
    if (!b.map_2m_range(HWMMU_VCPU_SHARED_VA, vcpu_shared_gpa, HWMMU_VCPU_SHARED_BYTES,
                        kPteRw | kPteUs, kPteRw | kPteUs | kPteNx)) {
        if (error) *error = "boot PT overflow mapping KvmVcpuShared";
        return false;
    }

    /* 3. PML4[258]: Monitor (RWX, U/S=1 so Ring-3 JIT can CALL vector helpers directly;
     *    guest CR4 has SMEP off), Global (RW NX, U/S=0),
     *    ExTable (RO NX, U/S=0), Shadow PT Pool (RW NX, U/S=0) */
    if (!b.map_2m_range(HWMMU_MONITOR_VA_BASE, HWMMU_MONITOR_GPA_BASE, HWMMU_MONITOR_BYTES,
                        kPteRw | kPteUs, kPteRw | kPteUs /* executable */) ||
        !b.map_2m_range(HWMMU_GLOBAL_VA_BASE, HWMMU_GLOBAL_GPA_BASE, HWMMU_GLOBAL_BYTES, kPteRw,
                        kPteRw | kPteNx) ||
        !b.map_2m_range(HWMMU_EXTABLE_VA_BASE, HWMMU_EXTABLE_GPA_BASE, HWMMU_EXTABLE_BYTES, kPteRw,
                        kPteNx /* RO + NX */) ||
        !b.map_2m_range(HWMMU_SHADOW_PT_VA_BASE, HWMMU_SHADOW_PT_GPA_BASE, HWMMU_SHADOW_PT_BYTES,
                        kPteRw, kPteRw | kPteNx)) {
        if (error) *error = "boot PT overflow mapping Ring-0 monitor/tables";
        return false;
    }

    /* 4. PML4[259]: 512 GiB 1:1 Guest Physical RAM identity map via 512 x 1 GiB pdpe1gb pages! */
    uint64_t pdpt_259_gpa = b.alloc_page();
    if (pdpt_259_gpa == 0) {
        if (error) *error = "boot PT overflow allocating PML4[259] PDPT";
        return false;
    }
    b.page_va(0)[259] = pdpt_259_gpa | kPteP | kPteRw; /* U/S=0 */
    uint64_t *pdpt_259 = b.gpa_to_host(pdpt_259_gpa);
    for (uint64_t i = 0; i < 512ULL; ++i) {
        pdpt_259[i] = (i << 30) | kPteP | kPteRw | kPtePs | kPteNx;
    }

    return true;
}

bool KvmVcpu::init_cpuid_and_sregs(std::string *error)
{
    /* Expose host CPUID (PCID, INVPCID, FSGSBASE, PDPE1GB, AVX2, BMI1/2, NX) to the vCPU. */
    constexpr size_t kMaxEntries = 256;
    std::vector<uint8_t> buf(sizeof(struct kvm_cpuid2) +
                             kMaxEntries * sizeof(struct kvm_cpuid_entry2));
    auto *cpuid = reinterpret_cast<struct kvm_cpuid2 *>(buf.data());
    cpuid->nent = kMaxEntries;
    if (::ioctl(vm_->kvm_fd(), KVM_GET_SUPPORTED_CPUID, cpuid) < 0) {
        if (error) *error = std::string("KVM_GET_SUPPORTED_CPUID failed: ") + std::strerror(errno);
        return false;
    }
    if (::ioctl(vcpu_fd_, KVM_SET_CPUID2, cpuid) < 0) {
        if (error) *error = std::string("KVM_SET_CPUID2 failed: ") + std::strerror(errno);
        return false;
    }

    /* Configure 64-bit Long Mode + PCID + FSGSBASE + SSE/AVX2 in sregs. */
    struct kvm_sregs sregs {};
    if (::ioctl(vcpu_fd_, KVM_GET_SREGS, &sregs) < 0) {
        if (error) *error = std::string("KVM_GET_SREGS failed: ") + std::strerror(errno);
        return false;
    }

    const uint64_t boot_pml4_gpa =
        HWMMU_SHADOW_PT_GPA_BASE + static_cast<uint64_t>(slot_id_) * HWMMU_SHADOW_PT_PER_VCPU;
    sregs.cr3 = boot_pml4_gpa;
    sregs.cr4 = kCr4Pae | kCr4Pge | kCr4Osfxsr | kCr4Osxmmexcpt | kCr4Fsgsbase | kCr4Pcide;
    const bool has_xcrs = ::ioctl(vm_->kvm_fd(), KVM_CHECK_EXTENSION, KVM_CAP_XCRS) > 0;
    if (has_xcrs)
        sregs.cr4 |= kCr4Osxsave;
    sregs.cr0 = kCr0Pe | kCr0Mp | kCr0Et | kCr0Ne | kCr0Wp | kCr0Pg;
    sregs.efer = kEferLme | kEferLma | kEferNxe;

    struct kvm_segment cs {};
    cs.base = 0;
    cs.limit = 0xffffffffu;
    cs.selector = 0x08;
    cs.type = 0x0b;
    cs.present = 1;
    cs.dpl = 0;
    cs.db = 0;
    cs.s = 1;
    cs.l = 1;
    cs.g = 1;

    struct kvm_segment ds {};
    ds.base = 0;
    ds.limit = 0xffffffffu;
    ds.selector = 0x10;
    ds.type = 0x03;
    ds.present = 1;
    ds.dpl = 0;
    ds.db = 1;
    ds.s = 1;
    ds.l = 0;
    ds.g = 1;

    sregs.cs = cs;
    sregs.ds = ds;
    sregs.es = ds;
    sregs.fs = ds;
    sregs.ss = ds;
    sregs.gs = ds;
    sregs.gs.base = HWMMU_VCPU_SHARED_VA;

    if (::ioctl(vcpu_fd_, KVM_SET_SREGS, &sregs) < 0) {
        if (error) *error = std::string("KVM_SET_SREGS failed: ") + std::strerror(errno);
        return false;
    }

    /* Enable x87 + SSE + AVX in XCR0 if supported. */
    if (has_xcrs) {
        struct kvm_xcrs xcrs {};
        if (::ioctl(vcpu_fd_, KVM_GET_XCRS, &xcrs) == 0) {
            xcrs.nr_xcrs = 1;
            xcrs.xcrs[0].xcr = 0;
            xcrs.xcrs[0].value = 0x7ULL; /* x87 | SSE | AVX */
            (void)::ioctl(vcpu_fd_, KVM_SET_XCRS, &xcrs);
        }
    }

    /* Standard IEEE-754 FPU/MXCSR state. */
    struct kvm_fpu fpu {};
    fpu.fcw = 0x037fu;
    fpu.mxcsr = 0x1f80u;
    (void)::ioctl(vcpu_fd_, KVM_SET_FPU, &fpu);

    /* Initial Ring-0 registers: RIP = _start, RSP = per-vCPU boot stack at top of 2 MiB monitor slab */
    struct kvm_regs regs {};
    regs.rip = HWMMU_MONITOR_VA_BASE;
    regs.rsp = HWMMU_MONITOR_VA_BASE + HWMMU_MONITOR_BYTES -
               static_cast<uint64_t>(slot_id_) * 16384ULL - 16ULL;
    regs.rdi = slot_id_;
    regs.rflags = 0x0002ULL;
    if (::ioctl(vcpu_fd_, KVM_SET_REGS, &regs) < 0) {
        if (error) *error = std::string("KVM_SET_REGS failed: ") + std::strerror(errno);
        return false;
    }

    return true;
}

std::unique_ptr<KvmVcpu> KvmVcpu::create(std::shared_ptr<KvmVm> vm, unsigned preferred_id,
                                         std::string *error)
{
    if (!vm) {
        if (error) *error = "null KvmVm";
        return nullptr;
    }
    int slot = vm->alloc_vcpu_slot(preferred_id);
    if (slot < 0) {
        if (error) *error = "exhausted HWMMU_MAX_VCPUS slots";
        return nullptr;
    }

    std::unique_ptr<KvmVcpu> vc(new KvmVcpu());
    vc->vm_ = std::move(vm);
    vc->slot_id_ = static_cast<unsigned>(slot);
    vc->shared_base_ = vc->vm_->vcpu_shared_host(vc->slot_id_);
    vc->shadow_pt_base_ = vc->vm_->shadow_pt_host(vc->slot_id_);
    std::memset(vc->shared_base_, 0, HWMMU_VCPU_SHARED_BYTES);
    vc->ctrl()->vcpu_id = vc->slot_id_;

    vc->vcpu_fd_ = ::ioctl(vc->vm_->vm_fd(), KVM_CREATE_VCPU, static_cast<unsigned long>(slot));
    if (vc->vcpu_fd_ < 0) {
        if (error) *error = std::string("KVM_CREATE_VCPU failed: ") + std::strerror(errno);
        return nullptr;
    }

    int mmap_sz = ::ioctl(vc->vm_->kvm_fd(), KVM_GET_VCPU_MMAP_SIZE, 0);
    if (mmap_sz <= 0) {
        if (error) *error = "KVM_GET_VCPU_MMAP_SIZE failed";
        return nullptr;
    }
    vc->run_mmap_size_ = static_cast<size_t>(mmap_sz);
    vc->run_ = static_cast<struct kvm_run *>(
        ::mmap(nullptr, vc->run_mmap_size_, PROT_READ | PROT_WRITE, MAP_SHARED, vc->vcpu_fd_, 0));
    if (vc->run_ == MAP_FAILED) {
        vc->run_ = nullptr;
        if (error) *error = std::string("mmap(kvm_run) failed: ") + std::strerror(errno);
        return nullptr;
    }

    if (!vc->init_boot_page_tables(error) || !vc->init_cpuid_and_sregs(error))
        return nullptr;

    /* Run 1-shot Ring-0 monitor handshake (sets up GDT/IDT/TSS & pauses at outb(0xE0, READY)). */
    for (;;) {
        int rc = ::ioctl(vc->vcpu_fd_, KVM_RUN, 0);
        if (rc < 0) {
            if (errno == EINTR) continue;
            if (error) *error = std::string("KVM_RUN handshake failed: ") + std::strerror(errno);
            return nullptr;
        }
        if (vc->run_->exit_reason == KVM_EXIT_INTR)
            continue;
        if (vc->run_->exit_reason == KVM_EXIT_IO &&
            vc->run_->io.port == HWMMU_IO_EXIT_PORT &&
            vc->ctrl()->exit_reason == HWMMU_EXIT_READY) {
            break;
        }
        if (error) {
            *error = "KVM handshake unexpected exit_reason=" +
                     std::to_string(vc->run_->exit_reason) +
                     " ctrl_exit=" + std::to_string(vc->ctrl()->exit_reason);
        }
        return nullptr;
    }

    return vc;
}

void KvmVcpu::queue_tlbi_full()
{
    KvmVcpuCtrl *c = ctrl();
    c->dbg_tlbi_ops[4]++;
    c->tlbi_full_pending = 1u;
    c->tlbi_cmd_count = 0u;
}

void KvmVcpu::queue_tlbi_va(uint64_t va, unsigned page_shift, uint16_t asid, bool all_asids)
{
    KvmVcpuCtrl *c = ctrl();
    if (c->tlbi_full_pending)
        return;
    if (c->tlbi_cmd_count >= HWMMU_MAX_TLBI_CMDS) {
        queue_tlbi_full();
        return;
    }
    HwMmuTlbiCmd &cmd = c->tlbi_cmds[c->tlbi_cmd_count++];
    cmd.kind = HWMMU_TLBI_VA;
    cmd.page_shift = static_cast<uint8_t>(page_shift);
    cmd.asid = all_asids ? 0xffffu : asid;
    cmd.count = 1u;
    cmd.va = va;
}

void KvmVcpu::queue_tlbi_asid(uint16_t asid)
{
    KvmVcpuCtrl *c = ctrl();
    if (c->tlbi_full_pending)
        return;
    if (c->tlbi_cmd_count >= HWMMU_MAX_TLBI_CMDS) {
        queue_tlbi_full();
        return;
    }
    HwMmuTlbiCmd &cmd = c->tlbi_cmds[c->tlbi_cmd_count++];
    cmd.kind = HWMMU_TLBI_ASID;
    cmd.page_shift = 14u;
    cmd.asid = asid;
    cmd.count = 0u;
    cmd.va = 0ULL;
}

void KvmVcpu::queue_tlbi_range(uint64_t va, unsigned page_shift, uint32_t count, uint16_t asid,
                               bool all_asids)
{
    KvmVcpuCtrl *c = ctrl();
    if (c->tlbi_full_pending)
        return;
    if (count > 512u || c->tlbi_cmd_count >= HWMMU_MAX_TLBI_CMDS) {
        queue_tlbi_full();
        return;
    }
    HwMmuTlbiCmd &cmd = c->tlbi_cmds[c->tlbi_cmd_count++];
    cmd.kind = HWMMU_TLBI_RANGE;
    cmd.page_shift = static_cast<uint8_t>(page_shift);
    cmd.asid = all_asids ? 0xffffu : asid;
    cmd.count = count;
    cmd.va = va;
}

void KvmVcpu::queue_excl_wp_pa(uint64_t pa_page)
{
    KvmVcpuCtrl *c = ctrl();
    if (c->tlbi_full_pending)
        return;
    if (c->tlbi_cmd_count >= HWMMU_MAX_TLBI_CMDS) {
        queue_tlbi_full();
        return;
    }
    HwMmuTlbiCmd &cmd = c->tlbi_cmds[c->tlbi_cmd_count++];
    cmd.kind = HWMMU_TLBI_WP_PA_ADD;
    cmd.page_shift = 12u;
    cmd.asid = 0xffffu;
    cmd.count = 1u;
    cmd.va = pa_page & ~0xfffULL;
}

uint64_t KvmVcpu::run_ring3(uint64_t entry_rip_kvm, uint64_t arg0, std::string *error)
{
    KvmVcpuCtrl *c = ctrl();
    c->entry_rip = entry_rip_kvm;
    c->entry_rsp = HWMMU_VCPU_SHARED_VA + HWMMU_OFF_R3_STACK_TOP;
    c->entry_r15 = HWMMU_VCPU_SHARED_VA + HWMMU_OFF_CPU_REGS;
    c->entry_arg0 = arg0;
    c->exit_reason = HWMMU_EXIT_FATAL;
    uint64_t l_runs = 0, l_eintr = 0, l_intr = 0;

    for (;;) {
        l_runs++;
        int rc = ::ioctl(vcpu_fd_, KVM_RUN, 0);
        if (rc < 0) {
            if (errno == EINTR) {
                l_eintr++;
                continue;
            }
            if (error) *error = std::string("KVM_RUN failed: ") + std::strerror(errno);
            c->stat_kvm_runs += l_runs; c->stat_kvm_eintr += l_eintr; c->stat_kvm_intr += l_intr;
            return HWMMU_EXIT_FATAL;
        }
        if (run_->exit_reason == KVM_EXIT_INTR) {
            l_intr++;
            continue;
        }
        if (run_->exit_reason == KVM_EXIT_IO && run_->io.port == HWMMU_IO_EXIT_PORT) {
            const uint32_t er = c->exit_reason;
            const uint32_t m = c->mmu_mode & 3u;
            if (er == HWMMU_EXIT_NORMAL || er == HWMMU_EXIT_CHAIN_MISS)
                c->stat_exit_normal_mode[m]++;
            else if (er == HWMMU_EXIT_COLD_ABORT)
                c->stat_exit_cold_mode[m]++;
            else
                c->stat_exit_other++;
            c->stat_kvm_runs += l_runs; c->stat_kvm_eintr += l_eintr; c->stat_kvm_intr += l_intr;
            return c->exit_reason;
        }
        c->stat_exit_other++;
        if (error) {
            *error = "KVM_RUN unexpected exit_reason=" + std::to_string(run_->exit_reason);
        }
        c->stat_kvm_runs += l_runs; c->stat_kvm_eintr += l_eintr; c->stat_kvm_intr += l_intr;
        return HWMMU_EXIT_FATAL;
    }
}

} // namespace hwmmu
} // namespace xlt
