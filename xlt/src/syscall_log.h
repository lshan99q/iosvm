// SPDX-License-Identifier: MIT
/*
 * syscall_log.h — opt-in EL0 SVC tracer with paired return values.
 *
 * XLT_SYSCALL_LOG=1 makes the engine record every EL0 `svc` (the guest syscall instruction) with
 * the registers the guest passes in, and pair it with the x0 the handler returns when the next
 * ERET drops back to EL0. Records go to a ring buffer first; the ring is written to
 * XLT_SYSCALL_LOG_FILE (default /tmp/xlt-syscalls.log) when the engine exits or is terminated,
 * so an enabled trace costs a branch on the exception path and one file write at the end, not a
 * per-instruction probe that would perturb the launchd timing this trace is meant to observe.
 */
#ifndef XLT_SYSCALL_LOG_H
#define XLT_SYSCALL_LOG_H

#include <cstddef>
#include <cstdint>

namespace xlt
{

struct SyscallRec {
    uint64_t idx = 0;     /* chronological index, 0 = empty slot */
    uint64_t vt = 0;      /* entry timestamp, steady-clock ns */
    uint64_t svc_pc = 0;  /* the EL0 PC of the `svc` instruction itself */
    uint64_t ret_pc = 0;  /* ELR the handler was entered with (svc_pc + 4) */
    uint64_t x8 = 0;      /* Darwin arm64 syscall number (x16 is the other ABI slot) */
    uint64_t x16 = 0;
    uint64_t a0 = 0;
    uint64_t a1 = 0;
    uint64_t a2 = 0;
    uint64_t a3 = 0;
    uint64_t ret = 0;     /* x0 when the handler returned to EL0 */
    uint64_t ret_vt = 0;  /* timestamp of the ERET to EL0 */
    uint32_t cpu = 0;
    uint32_t imm = 0;     /* SVC immediate (0x80 for Darwin syscalls) */
    uint32_t matched = 0; /* 1 once ret/ret_vt were filled in */
};

class SyscallLog
{
public:
    static SyscallLog &instance();

    /* True when XLT_SYSCALL_LOG is set (read once at first use). */
    bool enabled() const { return enabled_; }

    /* Record an EL0 svc entry. x points at the 31 general registers. */
    void entry(uint32_t cpu, uint64_t svc_pc, uint64_t ret_pc, uint32_t imm, const uint64_t *x);

    /* A handler returned to EL0. Pairs with the newest pending entry whose ret_pc equals elr. */
    void ret_to_el0(uint32_t cpu, uint64_t x0, uint64_t elr);

    /* Write the ring (and a per-syscall-number summary) out. Called from atexit and from the
     * termination signal handler; idempotent and safe to call with tracing disabled. */
    void dump(const char *why);

    size_t records() const { return count_; }
    size_t capacity() const { return kCapacity; }

private:
    SyscallLog();
    static constexpr size_t kCapacity = 1u << 16;
    static constexpr unsigned kMaxCpus = 8;
    static constexpr unsigned kPendingPerCpu = 8;

    struct Pending {
        uint64_t ret_pc = 0;
        size_t slot = 0;
        bool valid = false;
    };

    bool enabled_ = false;
    bool dumped_ = false;
    const char *path_ = nullptr;
    uint64_t start_ns_ = 0;
    SyscallRec *ring_ = nullptr;
    size_t head_ = 0;  /* number of records ever taken */
    size_t count_ = 0; /* live records in the ring */
    Pending pending_[kMaxCpus][kPendingPerCpu];
    unsigned pending_count_[kMaxCpus] = {0};
};

/* Darwin arm64 syscall names, for the human-readable summary. Returns "" when unknown. */
const char *syscall_name(uint64_t num);

} // namespace xlt

#endif /* XLT_SYSCALL_LOG_H */
