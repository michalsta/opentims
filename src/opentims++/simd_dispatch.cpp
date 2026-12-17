/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// Chooses the decode kernels' level at run time (see simd_kernels.h).
//
// Compiled at the build's own flags, never a raised -march: it runs before
// anything has established what the CPU can do. Its own copy of the kernels,
// built at those same flags, is the baseline level.
//
// OPENTIMS_SIMD_DISPATCH is defined by the CMake builds that also compile
// simd_kernels_v2/v3/v4.cpp (opentims_add_simd_levels). Without it (the unity
// build, the R package, MSVC, non-x86) the baseline is the only level.

#include <atomic>
#include <cstdlib>
#include <cstring>
#include "simd_kernels.h"

#define OPENTIMS_SIMD_NS level_baseline
#include "simd_kernels_impl.h"
#undef OPENTIMS_SIMD_NS

#if defined(OPENTIMS_SIMD_DISPATCH) && (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#define OPENTIMS_SIMD_LEVELS 1
#include <cpuid.h>
#else
#define OPENTIMS_SIMD_LEVELS 0
#endif

namespace opentims_simd
{

#if OPENTIMS_SIMD_LEVELS
// Defined by the level translation units, each compiled with its own flags.
// Reached only through these declarations, so nothing of theirs is inlined here.
namespace level_v2 { extern const DecodeKernels kernels; }
namespace level_v3 { extern const DecodeKernels kernels; }
namespace level_v4 { extern const DecodeKernels kernels; }
#endif

namespace
{

constexpr const DecodeKernels* level_table(SimdLevel level)
{
    switch(level)
    {
        case SIMD_LEVEL_BASELINE: return &level_baseline::kernels;
#if OPENTIMS_SIMD_LEVELS
        case SIMD_LEVEL_V2:       return &level_v2::kernels;
        case SIMD_LEVEL_V3:       return &level_v3::kernels;
        case SIMD_LEVEL_V4:       return &level_v4::kernels;
#endif
        default:                  return nullptr;
    }
}

#if OPENTIMS_SIMD_LEVELS
// CPUID and XGETBV read directly rather than through __builtin_cpu_supports,
// which needs __cpu_model from libgcc or compiler-rt: a program linked by
// something other than the compiler driver may have neither.
struct X86Features
{
    bool v2 = false, avx2 = false, fma = false;
    bool avx512f = false, avx512bw = false, avx512dq = false, avx512vl = false;
};

X86Features x86_features()
{
    X86Features f;
    unsigned int a, b, c, d;
    if(!__get_cpuid(1, &a, &b, &c, &d))
        return f;
    f.v2 = (c & bit_SSE3) && (c & bit_SSSE3) && (c & bit_SSE4_1) && (c & bit_SSE4_2) && (c & bit_POPCNT);
    // The OS must also save the wide registers (XCR0), or the CPU's AVX is unusable.
    // (macOS enables the AVX-512 state lazily, on first use, so AVX-512 Macs
    // report no v4 here: safe, merely slower.)
    if(!(c & bit_OSXSAVE))
        return f;
    unsigned int xcr0_lo, xcr0_hi;
    __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    const bool ymm = (xcr0_lo & 0x06) == 0x06;   // SSE and AVX state
    const bool zmm = (xcr0_lo & 0xe6) == 0xe6;   // plus opmask and ZMM state
    f.fma = ymm && (c & bit_FMA) && (c & bit_AVX);
    if(__get_cpuid_max(0, nullptr) < 7)
        return f;
    __cpuid_count(7, 0, a, b, c, d);
    f.avx2 = ymm && (b & bit_AVX2);
    f.avx512f = zmm && (b & bit_AVX512F);
    f.avx512dq = zmm && (b & bit_AVX512DQ);
    f.avx512bw = zmm && (b & bit_AVX512BW);
    f.avx512vl = zmm && (b & bit_AVX512VL);
    return f;
}
#endif

bool cpu_supports(SimdLevel level)
{
    if(level == SIMD_LEVEL_BASELINE)
        return true;
#if OPENTIMS_SIMD_LEVELS
    const X86Features f = x86_features();
    switch(level)
    {
        case SIMD_LEVEL_V2: return f.v2;
        case SIMD_LEVEL_V3: return f.v2 && f.avx2 && f.fma;
        case SIMD_LEVEL_V4: return f.v2 && f.avx2 && f.fma && f.avx512f && f.avx512bw && f.avx512dq && f.avx512vl;
        default:            return false;
    }
#else
    return false;
#endif
}

// Present in the binary (its TU got its flags) and runnable here.
bool level_usable(SimdLevel level)
{
    const DecodeKernels* t = level_table(level);
    return t != nullptr && t->correct_intensities != nullptr && cpu_supports(level);
}

SimdLevel best_level()
{
    SimdLevel best = SIMD_LEVEL_BASELINE;
    for(int l = SIMD_LEVEL_BASELINE; l < SIMD_LEVEL_COUNT; l++)
        if(level_usable(static_cast<SimdLevel>(l)))
            best = static_cast<SimdLevel>(l);
    return best;
}

struct Selection {
    SimdLevel level;
    const DecodeKernels* kernels;
};

// One immutable record per level, so publishing a selection is one pointer store.
constinit const Selection level_records[SIMD_LEVEL_COUNT] = {
    {SIMD_LEVEL_BASELINE, level_table(SIMD_LEVEL_BASELINE)},
    {SIMD_LEVEL_V2,       level_table(SIMD_LEVEL_V2)},
    {SIMD_LEVEL_V3,       level_table(SIMD_LEVEL_V3)},
    {SIMD_LEVEL_V4,       level_table(SIMD_LEVEL_V4)},
};

const Selection* compute_selection()
{
    SimdLevel level = best_level();
    // Ignored, rather than an error, if it names a level that is unavailable:
    // a stray environment variable must not stop the library.
    const char* env = std::getenv("OPENTIMS_SIMD_LEVEL");
    if(env != nullptr)
    {
        const SimdLevel wanted = simd_level_from_name(env);
        if(wanted != SIMD_LEVEL_COUNT && level_usable(wanted))
            level = wanted;
    }
    return &level_records[level];
}

// Resolved on first use. Two threads racing here compute the same answer, so
// only the publication needs care; an explicit set_simd_level() that lands
// meanwhile wins.
std::atomic<const Selection*> g_selection{nullptr};

const Selection& selection()
{
    const Selection* s = g_selection.load(std::memory_order_acquire);
    if(s != nullptr)
        return *s;
    const Selection* expected = nullptr;
    const Selection* computed = compute_selection();
    if(g_selection.compare_exchange_strong(expected, computed, std::memory_order_acq_rel, std::memory_order_acquire))
        return *computed;
    return *expected;
}

}  // anonymous namespace

const DecodeKernels& decode_kernels()
{
    return *selection().kernels;
}

const DecodeKernels& baseline_kernels()
{
    return level_baseline::kernels;
}

namespace
{
// Below it, ordinary stores won when measured (outputs reused from the caches);
// above about 54 MiB streaming did, on Alder Lake and Tiger Lake.
constexpr std::size_t default_stream_min_bytes = std::size_t(48) << 20;

std::atomic<std::size_t>& stream_min_bytes_setting()
{
    static std::atomic<std::size_t> value([]
    {
        const char* e = std::getenv("OPENTIMS_STREAM_MIN_BYTES");
        if(e == nullptr || *e == '\0')
            return default_stream_min_bytes;
        char* end = nullptr;
        const unsigned long long v = std::strtoull(e, &end, 10);
        return (end != nullptr && *end == '\0') ? std::size_t(v) : default_stream_min_bytes;
    }());
    return value;
}
}

std::size_t stream_min_bytes()
{
    return stream_min_bytes_setting().load(std::memory_order_relaxed);
}

void set_stream_min_bytes(std::size_t bytes)
{
    stream_min_bytes_setting().store(bytes, std::memory_order_relaxed);
}

SimdLevel current_simd_level()
{
    return selection().level;
}

bool simd_level_available(SimdLevel level)
{
    return level >= SIMD_LEVEL_BASELINE && level < SIMD_LEVEL_COUNT && level_usable(level);
}

bool set_simd_level(SimdLevel level)
{
    if(!simd_level_available(level))
        return false;
    g_selection.store(&level_records[level], std::memory_order_release);
    return true;
}

const char* simd_level_name(SimdLevel level)
{
    switch(level)
    {
        case SIMD_LEVEL_BASELINE: return "baseline";
        case SIMD_LEVEL_V2:       return "v2";
        case SIMD_LEVEL_V3:       return "v3";
        case SIMD_LEVEL_V4:       return "v4";
        default:                  return nullptr;
    }
}

SimdLevel simd_level_from_name(const char* name)
{
    for(int l = SIMD_LEVEL_BASELINE; l < SIMD_LEVEL_COUNT; l++)
        if(std::strcmp(name, simd_level_name(static_cast<SimdLevel>(l))) == 0)
            return static_cast<SimdLevel>(l);
    return SIMD_LEVEL_COUNT;
}

}  // namespace opentims_simd

#undef OPENTIMS_SIMD_LEVELS
