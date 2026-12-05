// SPDX-License-Identifier: MIT
#include "sampling.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace xlt
{

bool sampling_enabled = false;

namespace
{

constexpr size_t kRing = 4096;
constexpr size_t kHot = 4096;

struct Sample {
    uint64_t pc;
    uint64_t total;
    uint8_t el;
    uint8_t spsel;
};

struct Hot {
    uint64_t pc;
    uint32_t count;
};

std::array<Sample, kRing> g_ring{};
std::array<Hot, kHot> g_hot{};
size_t g_ring_pos = 0;
size_t g_ring_count = 0;
uint64_t g_total = 0;
uint64_t g_samples = 0;
uint64_t g_sample_period = 0;
uint64_t g_next_sample = 0;
uint64_t g_hb_ns = 0;
uint64_t g_dump_ns = 60ull * 1000000000ull;
uint64_t g_start_ns = 0;
uint64_t g_last_hb_ns = 0;
uint64_t g_last_dump_ns = 0;
uint64_t g_dxe_base = 0;
uint64_t g_kernel_base = 0;
bool g_initialised = false;

uint64_t now_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t env_u64(const char *name, uint64_t fallback)
{
    const char *value = std::getenv(name);
    if (value == nullptr || *value == '\0')
        return fallback;
    return std::strtoull(value, nullptr, 0);
}

void record(uint64_t pc, unsigned el, bool spsel)
{
    Sample &sample = g_ring[g_ring_pos];
    sample.pc = pc;
    sample.total = g_total;
    sample.el = static_cast<uint8_t>(el);
    sample.spsel = static_cast<uint8_t>(spsel ? 1 : 0);
    g_ring_pos = (g_ring_pos + 1) % kRing;
    if (g_ring_count < kRing)
        g_ring_count++;
    g_samples++;

    Hot &slot = g_hot[(pc >> 2) & (kHot - 1)];
    if (slot.pc == pc) {
        slot.count++;
    } else if (slot.count == 0) {
        slot.pc = pc;
        slot.count = 1;
    } else {
        slot.pc = pc;
        slot.count = 1;
    }
}

void heartbeat(uint64_t pc, const char *kind)
{
    const uint64_t now = now_ns();
    if (g_hb_ns != 0 && now - g_last_hb_ns >= g_hb_ns) {
        const double t = static_cast<double>(now - g_start_ns) / 1e9;
        std::fprintf(stderr, "XLTHB t=%.3f pc=%016llx insns=%llu kind=%s\n", t,
                     static_cast<unsigned long long>(pc), static_cast<unsigned long long>(g_total),
                     kind);
        g_last_hb_ns = now;
    }
    if (now - g_last_dump_ns >= g_dump_ns) {
        sampling_dump();
        g_last_dump_ns = now;
    }
}

long long relative(uint64_t pc, uint64_t base)
{
    if (base == 0)
        return 0;
    return static_cast<long long>(pc - base);
}

} // namespace

void sampling_init()
{
    if (g_initialised)
        return;
    g_initialised = true;

    const char *hb = std::getenv("XLT_HB");
    const char *period = std::getenv("XLT_PC_SAMPLE");
    if (hb != nullptr && *hb != '\0')
        g_hb_ns = env_u64("XLT_HB", 0) * 1000000000ull;
    if (period != nullptr && *period != '\0')
        g_sample_period = env_u64("XLT_PC_SAMPLE", 0);
    g_dxe_base = env_u64("XLT_DXE_BASE", 0);
    g_kernel_base = env_u64("XLT_KERNEL_BASE", 0);

    sampling_enabled = g_hb_ns != 0 || g_sample_period != 0;
    g_start_ns = now_ns();
    g_last_hb_ns = g_start_ns;
    g_last_dump_ns = g_start_ns;
    g_next_sample = g_sample_period;
    if (sampling_enabled)
        std::atexit(sampling_dump);
}

void sampling_p2(uint64_t pc, unsigned el, bool spsel)
{
    g_total++;
    if (g_sample_period != 0 && g_total >= g_next_sample) {
        record(pc, el, spsel);
        g_next_sample += g_sample_period;
    }
    heartbeat(pc, "p2");
}

void sampling_jit(uint64_t pc, uint64_t block_insns)
{
    g_total += block_insns;
    if (g_sample_period != 0 && g_total >= g_next_sample) {
        record(pc, 1, true);
        g_next_sample += g_sample_period;
    }
    heartbeat(pc, "jit");
}

void sampling_dump()
{
    if (!sampling_enabled)
        return;
    const uint64_t now = now_ns();
    std::fprintf(
        stderr, "XLTPCDUMP t=%.3f total=%llu samples=%llu dxe=%016llx kernel=%016llx\n",
        static_cast<double>(now - g_start_ns) / 1e9, static_cast<unsigned long long>(g_total),
        static_cast<unsigned long long>(g_samples), static_cast<unsigned long long>(g_dxe_base),
        static_cast<unsigned long long>(g_kernel_base));

    std::array<Hot, kHot> hot = g_hot;
    std::sort(hot.begin(), hot.end(), [](const Hot &a, const Hot &b) { return a.count > b.count; });
    const size_t top = std::min<size_t>(20, kHot);
    for (size_t i = 0; i < top; i++) {
        if (hot[i].count == 0)
            break;
        std::fprintf(stderr, "XLTPCHOT rank=%zu pc=%016llx count=%u rel_dxe=%lld rel_kernel=%lld\n",
                     i + 1, static_cast<unsigned long long>(hot[i].pc), hot[i].count,
                     relative(hot[i].pc, g_dxe_base), relative(hot[i].pc, g_kernel_base));
    }
    const size_t last = std::min<size_t>(32, g_ring_count);
    for (size_t i = 0; i < last; i++) {
        const size_t index = (g_ring_pos + kRing - last + i) % kRing;
        const Sample &sample = g_ring[index];
        std::fprintf(
            stderr,
            "XLTPCLAST i=%zu pc=%016llx total=%llu el=%u spsel=%u rel_dxe=%lld rel_kernel=%lld\n",
            i, static_cast<unsigned long long>(sample.pc),
            static_cast<unsigned long long>(sample.total), sample.el, sample.spsel,
            relative(sample.pc, g_dxe_base), relative(sample.pc, g_kernel_base));
    }
}

} // namespace xlt
