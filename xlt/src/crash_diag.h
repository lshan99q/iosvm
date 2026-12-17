// SPDX-License-Identifier: MIT
/*
 * crash_diag.h — M1.32bs host crash self-diagnosis for the xlt engine.
 *
 * Default off.  When the environment variable XLT_CRASH_DIAG is set to a non-empty value
 * other than "0", install_once() installs async-signal-safe handlers for SIGSEGV, SIGBUS,
 * SIGABRT and SIGILL.  A crash then prints (with write(2) and backtrace_symbols_fd(3)):
 * siginfo si_addr/si_code, the host ucontext PC/SP/registers, the host backtrace, the
 * current engine index, the guest block-PC ring and the IR of the block being compiled.
 *
 * With the knob unset nothing is installed and every hook below is a single relaxed atomic
 * load (predictable, false) — the engine's default behaviour is unchanged.
 */
#ifndef XLT_CRASH_DIAG_H
#define XLT_CRASH_DIAG_H

#include <atomic>
#include <cstdint>

namespace xlt
{

/* Set by crash_diag_install_once() when the knob is on.  Read by the hot-path hooks. */
extern std::atomic<bool> g_crash_diag_active;

inline bool crash_diag_enabled()
{
    return g_crash_diag_active.load(std::memory_order_relaxed);
}

/* Idempotent: reads XLT_CRASH_DIAG, installs the handlers and the alternate signal stack
 * once.  A no-op when the knob is off.  Safe to call on every engine entry. */
void crash_diag_install_once();

/* Per-thread execution identity shown in the crash report.  Called by the engine dispatcher
 * on every slice; the role string is copied (bounded) into thread-local storage. */
void crash_diag_set_thread_engine(unsigned engine_index, unsigned engine_count);
void crash_diag_set_thread_role(const char *role);

/* Hot-path hooks (inline-guarded by crash_diag_enabled() at the call site). */
void crash_diag_note_block_slow(uint64_t guest_pc, uint32_t word);
inline void crash_diag_note_block(uint64_t guest_pc, uint32_t word = 0)
{
    if (crash_diag_enabled())
        crash_diag_note_block_slow(guest_pc, word);
}

/* Snapshot of the IR of the block currently being compiled on this thread (tail-capped). */
void crash_diag_set_current_ir(uint64_t block_pc, const char *ir, unsigned len);

/* Print a report immediately (for tests and fatal paths).  Async-signal-safe. */
void crash_diag_report(int fd);

} // namespace xlt

#ifdef __cplusplus
extern "C" {
#endif

/* C entry points for the QEMU accelerator (libxlt_c). */
void xlt_crash_diag_install(void);
void xlt_crash_diag_set_thread_role(const char *role);

#ifdef __cplusplus
}
#endif

#endif /* XLT_CRASH_DIAG_H */
