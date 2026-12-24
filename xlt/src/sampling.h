// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace xlt
{

/* True when XLT_HB or XLT_PC_SAMPLE is configured. */
extern bool sampling_enabled;

/* True only when XLT_PC_SAMPLE is configured (requires per-block PC tracking; XLT_HB does not). */
extern bool sampling_pc_enabled;

/* Initialise sampling and optional XLT_HOST_PROF=1 SIGPROF host profiler. */
void sampling_init();

/* Read the sampling env knobs once per engine; sampling_arm_thread() only arms the
 * per-thread SIGPROF timer and may be called on every slice. */
void sampling_configure();
void sampling_arm_thread();
/* Diagnostic: write the raw host profile when a periodic snapshot was requested. */
void sampling_maybe_snapshot();

/* Slow paths; callers guard with sampling_enabled. */
void sampling_p2(uint64_t pc, unsigned el, bool spsel);
void sampling_jit(uint64_t pc, uint64_t block_insns);

/* Print the current ring/histogram; also registered with atexit. */
void sampling_dump();

} // namespace xlt
