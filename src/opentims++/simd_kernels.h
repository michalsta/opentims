/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

#pragma once

#include <cstddef>
#include <cstdint>

// ---------------------------------------------------------------------------
// The frame decoder's vector kernels, and the runtime choice between builds of
// them for different instruction-set levels.
//
// The distributed builds have no -march (an x86-64 wheel targets SSE2), while
// most machines running them have AVX2 or better. So, in the CMake builds on
// x86 with GCC or Clang, the kernels are compiled once per level, each in its
// own translation unit with that level's flags (simd_kernels_<level>.cpp), and
// the best one the CPU supports is picked at first use (simd_dispatch.cpp).
//
// Why separate translation units and not target attributes or target_clones:
// the kernels pick their code by the -m flags' predefined macros (__AVX2__ and
// the like), which a target attribute does not set. And why the interface below is plain pointers and numbers:
// a TU built for AVX-512 emits AVX-512 code into its copy of every inline or
// template function it instantiates, and the linker keeps one copy of each for
// the whole program. If a level TU shared any inline function with the rest of
// the library, a CPU without AVX-512 could end up running the AVX-512 copy.
// So the level TUs include nothing of the library but this header, their
// kernels are static, and only the tables have external linkage. (IsoSpec and
// nwgrad do the same, for the same reasons.)
//
// Without dispatch (the unity build opentims_all.cpp, the R package, MSVC,
// non-x86) the kernels are compiled once, into simd_dispatch.cpp, at whatever
// flags the build uses. They are intrinsics on x86 and AArch64 (see
// simd_kernels_impl.h), so they do not depend on what a compiler's
// auto-vectoriser makes of a loop; plain loops elsewhere.
// ---------------------------------------------------------------------------

namespace opentims_simd
{

//! out[i] = b0[i] | b1[i] << 8 | b2[i] << 16 | b3[i] << 24 for i < n.
/*! Bruker stores a frame's 32-bit words as four byte planes: all the low bytes,
    then all the second bytes, and so on. This puts n words back together. */
typedef void (*unshuffle_fn)(uint32_t* out,
                             const char* b0, const char* b1, const char* b2, const char* b3,
                             std::size_t n);

//! The same for n (TOF delta, intensity) word pairs, into two arrays:
//! deltas[k] is word 2k, intensities[k] word 2k + 1.
typedef void (*unshuffle_pairs_fn)(uint32_t* deltas, uint32_t* intensities,
                                   const char* b0, const char* b1, const char* b2, const char* b3,
                                   std::size_t n);

//! v[i] = round(v[i] * correction), limited to [0, UINT32_MAX]; 0 for a NaN.
/*! Exactly static_cast<uint32_t>(clamp(double(v) * correction + 0.5)), with no
    fused multiply-add, so every level gives the same bits as
    TimsFrame::correct_intensity. */
typedef void (*correct_fn)(uint32_t* v, std::size_t n, double correction);

//! unshuffle_pairs, then correct on the intensities, in one pass: the same
//! output, without storing the uncorrected intensities first.
typedef void (*unshuffle_correct_fn)(uint32_t* deltas, uint32_t* intensities,
                                     const char* b0, const char* b1, const char* b2, const char* b3,
                                     std::size_t n, double correction);

//! mz[i] = (intercept + slope * tofs[i])^2, the open-source TOF to m/z
//! conversion: multiply and add not fused, so the same bits at every level.
typedef void (*tof_to_mz_fn)(double* mz, const uint32_t* tofs, std::size_t n, double intercept, double slope);
//! The same from TOFs given as doubles.
typedef void (*tof_to_mz_f64_fn)(double* mz, const double* tofs, std::size_t n, double intercept, double slope);
//! im[i] = intercept + slope * scans[i], the open-source scan to 1/K0
//! conversion, unfused likewise; from scan numbers as uint32 or double.
typedef void (*scan_to_im_fn)(double* im, const uint32_t* scans, std::size_t n, double intercept, double slope);
typedef void (*scan_to_im_f64_fn)(double* im, const double* scans, std::size_t n, double intercept, double slope);

//! v[i] = start + v[0] + ... + v[i] for i < n, modulo 2^32 (TOFs from their
//! deltas). Returns the last sum (start if n is 0).
typedef uint32_t (*prefix_sum_fn)(uint32_t* v, std::size_t n, uint32_t start);

//! dst[i] = src[i] for i < n, words of 4 bytes, by stores that bypass the
//! caches where the target has them (x86's non-temporal stores; elsewhere a
//! plain copy). For outputs far larger than the caches: an ordinary store first
//! reads the line it writes from memory, which halves the write bandwidth.
//! Call stream_fence() before other threads read what was written.
typedef void (*stream_copy_fn)(uint32_t* dst, const uint32_t* src, std::size_t n);
//! dst[i] = value for i < n, the same way.
typedef void (*stream_fill32_fn)(uint32_t* dst, uint32_t value, std::size_t n);
typedef void (*stream_fill64_fn)(double* dst, double value, std::size_t n);
typedef void (*stream_fence_fn)();

struct DecodeKernels {
    unshuffle_fn       unshuffle = nullptr;
    unshuffle_pairs_fn unshuffle_pairs = nullptr;
    correct_fn         correct_intensities = nullptr;
    unshuffle_correct_fn unshuffle_correct = nullptr;
    tof_to_mz_fn       tof_to_mz = nullptr;
    tof_to_mz_f64_fn   tof_to_mz_f64 = nullptr;
    scan_to_im_fn      scan_to_im = nullptr;
    scan_to_im_f64_fn  scan_to_im_f64 = nullptr;
    prefix_sum_fn      prefix_sum = nullptr;
    stream_copy_fn     stream_copy32 = nullptr;
    stream_fill32_fn   stream_fill32 = nullptr;
    stream_fill64_fn   stream_fill64 = nullptr;
    stream_fence_fn    stream_fence = nullptr;
    const char*        name = nullptr;    /*!< "sse2", "sse4", "avx2", "avx512", "neon", "simd" or "plain loops": what the kernels are written for. */
    std::size_t        lanes = 0;   /*!< 32-bit lanes per vector register; 0 if this level was not built. */
};

//! Levels, ordered by capability; the highest usable one is the default.
enum SimdLevel {
    SIMD_LEVEL_BASELINE = 0,  /*!< The build's own flags: SSE2 on a plain x86-64 build, NEON on AArch64. */
    SIMD_LEVEL_V2       = 1,  /*!< x86-64-v2: SSE4.2 and POPCNT (SSE4.1 widens bytes to words in one instruction). */
    SIMD_LEVEL_V3       = 2,  /*!< x86-64-v3: AVX2 and FMA. */
    SIMD_LEVEL_V4       = 3,  /*!< x86-64-v4: AVX-512 F, BW, DQ and VL. */
    SIMD_LEVEL_COUNT    = 4
};

//! a * b, rounded to a double and never fused with a following addition into
//! a multiply-add, whatever the compiler's -ffp-contract setting or the build
//! path (R and unity builds pass no flags per file). Where fusing is possible
//! (FMA hardware: AArch64, x86 built with FMA) an empty asm statement makes the
//! product opaque; elsewhere it is a plain multiply. static: each translation
//! unit gets its own copy, so no level's code can stand in for another's.
static inline double mul_unfused(double a, double b)
{
    double p = a * b;
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__aarch64__) || defined(__FMA__) || defined(__FP_FAST_FMA) || defined(__ARM_FEATURE_FMA))
#  if defined(__aarch64__) || defined(__arm__)
    __asm__("" : "+w"(p));
#  elif (defined(__x86_64__) || defined(__i386__)) && defined(__SSE2__)
    __asm__("" : "+x"(p));
#  else
    __asm__("" : "+m"(p));
#  endif
#endif
    return p;
}

//! The kernels selected for this machine: resolved on first call.
const DecodeKernels& decode_kernels();

//! Extractions writing at least this many bytes use streaming stores (see
//! stream_copy32), if their output memory is already resident. Default 48 MiB,
//! or the environment variable OPENTIMS_STREAM_MIN_BYTES; the setter is for tests.
std::size_t stream_min_bytes();
void set_stream_min_bytes(std::size_t bytes);

//! The baseline build's kernels, whatever the selected level (for tests).
const DecodeKernels& baseline_kernels();

SimdLevel current_simd_level();

//! Present in this build and runnable on this CPU.
bool simd_level_available(SimdLevel level);

//! Force a level (tests, benchmarks, a CPU whose wide units are slow). Returns
//! false and changes nothing if the level is not available. Also settable
//! through the OPENTIMS_SIMD_LEVEL environment variable ("baseline", "v2",
//! "v3", "v4"), read when the selection is first resolved.
bool set_simd_level(SimdLevel level);

//! "baseline", "v2", "v3", "v4"; nullptr for anything else.
const char* simd_level_name(SimdLevel level);

//! The level of that name, or SIMD_LEVEL_COUNT if there is none.
SimdLevel simd_level_from_name(const char* name);

}  // namespace opentims_simd
