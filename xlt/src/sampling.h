// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace xlt
{

/* True when XLT_HB or XLT_PC_SAMPLE is configured. */
extern bool sampling_enabled;

/* Initialise sampling once. Parse environment variables here. */
void sampling_init();

/* Slow paths; callers guard with sampling_enabled. */
void sampling_p2(uint64_t pc, unsigned el, bool spsel);
void sampling_jit(uint64_t pc, uint64_t block_insns);

/* Print the current ring/histogram; also registered with atexit. */
void sampling_dump();

} // namespace xlt
