/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// The decode kernels, compiled once per translation unit that includes this:
// one per instruction-set level (see simd_kernels.h). Deliberately no include
// guard. Define OPENTIMS_SIMD_NS (the namespace for this level's copy) first.
//
// Include nothing of the library here except simd_kernels.h: see that header
// for why. Every function is static, so nothing in here has a definition the
// linker could share with another level; only `kernels` is external.
//
// Defining OPENTIMS_SIMD_PLAIN forces the plain loops even where
// <experimental/simd> exists (to compare the two).

#include <cstddef>
#include <cstdint>
#include "simd_kernels.h"

#ifndef OPENTIMS_SIMD_NS
#error "define OPENTIMS_SIMD_NS before including simd_kernels_impl.h"
#endif

#if !defined(OPENTIMS_SIMD_PLAIN) && defined(__has_include)
#if __has_include(<experimental/simd>)
#include <experimental/simd>
#endif
#endif
// libstdc++ defines this; libc++'s partial <experimental/simd> does not.
#if !defined(OPENTIMS_SIMD_PLAIN) && defined(__cpp_lib_experimental_parallel_simd)
#define OPENTIMS_SIMD_TS 1
#else
#define OPENTIMS_SIMD_TS 0
#endif

#if (defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)) && !defined(_M_ARM64EC)
#define OPENTIMS_SIMD_X86 1
#else
#define OPENTIMS_SIMD_X86 0
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define OPENTIMS_SIMD_RESTRICT __restrict
#else
#define OPENTIMS_SIMD_RESTRICT __restrict__
#endif

#include <cmath>
#include <cstring>
#if OPENTIMS_SIMD_X86
#include <immintrin.h>
#endif

// A multiply-add must not be fused: the levels with FMA would round
// differently from the ones without. The build passes -ffp-contract=off to the
// level TUs; Clang also honours this.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

namespace opentims_simd
{
namespace OPENTIMS_SIMD_NS
{

namespace
{

constexpr double uint32_max = 4294967295.0;  // exact
constexpr double two31 = 2147483648.0;

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define OPENTIMS_SIMD_LITTLE_ENDIAN 0
#else
#define OPENTIMS_SIMD_LITTLE_ENDIAN 1   // x86, AArch64, and MSVC's every target
#endif

// ---- Un-shuffling: plain loops at every level. ----
// Written as interleaved byte stores, out8[4i + p] = bp[i]: GCC turns that into
// byte/word unpacks on x86 and into st4 on AArch64, ~0.5 instructions a word.
// std::experimental::simd has no shuffles, and widening each plane to words
// and shifting them into place measured 2-5x slower (Alder Lake, Tiger Lake,
// Piledriver).

void unshuffle(uint32_t* out, const char* c0, const char* c1, const char* c2, const char* c3, std::size_t n)
{
    const unsigned char* OPENTIMS_SIMD_RESTRICT b0 = reinterpret_cast<const unsigned char*>(c0);
    const unsigned char* OPENTIMS_SIMD_RESTRICT b1 = reinterpret_cast<const unsigned char*>(c1);
    const unsigned char* OPENTIMS_SIMD_RESTRICT b2 = reinterpret_cast<const unsigned char*>(c2);
    const unsigned char* OPENTIMS_SIMD_RESTRICT b3 = reinterpret_cast<const unsigned char*>(c3);
#if OPENTIMS_SIMD_LITTLE_ENDIAN
    unsigned char* OPENTIMS_SIMD_RESTRICT o = reinterpret_cast<unsigned char*>(out);
    for(std::size_t i = 0; i < n; i++)
    {
        o[4 * i]     = b0[i];
        o[4 * i + 1] = b1[i];
        o[4 * i + 2] = b2[i];
        o[4 * i + 3] = b3[i];
    }
#else
    for(std::size_t i = 0; i < n; i++)
        out[i] = uint32_t(b0[i]) | (uint32_t(b1[i]) << 8) | (uint32_t(b2[i]) << 16) | (uint32_t(b3[i]) << 24);
#endif
}

// Straight into two arrays: measured faster than un-shuffling words and then
// splitting them (0.09 vs 0.11 ns a word on Alder Lake, 0.58 vs 0.77 on Piledriver).
void unshuffle_pairs(uint32_t* deltas_, uint32_t* intensities_,
                     const char* c0, const char* c1, const char* c2, const char* c3, std::size_t n)
{
    const unsigned char* OPENTIMS_SIMD_RESTRICT b0 = reinterpret_cast<const unsigned char*>(c0);
    const unsigned char* OPENTIMS_SIMD_RESTRICT b1 = reinterpret_cast<const unsigned char*>(c1);
    const unsigned char* OPENTIMS_SIMD_RESTRICT b2 = reinterpret_cast<const unsigned char*>(c2);
    const unsigned char* OPENTIMS_SIMD_RESTRICT b3 = reinterpret_cast<const unsigned char*>(c3);
#if OPENTIMS_SIMD_LITTLE_ENDIAN
    unsigned char* OPENTIMS_SIMD_RESTRICT d = reinterpret_cast<unsigned char*>(deltas_);
    unsigned char* OPENTIMS_SIMD_RESTRICT v = reinterpret_cast<unsigned char*>(intensities_);
    for(std::size_t k = 0; k < n; k++)
    {
        d[4 * k]     = b0[2 * k];
        d[4 * k + 1] = b1[2 * k];
        d[4 * k + 2] = b2[2 * k];
        d[4 * k + 3] = b3[2 * k];
        v[4 * k]     = b0[2 * k + 1];
        v[4 * k + 1] = b1[2 * k + 1];
        v[4 * k + 2] = b2[2 * k + 1];
        v[4 * k + 3] = b3[2 * k + 1];
    }
#else
    for(std::size_t k = 0; k < n; k++)
    {
        deltas_[k] = uint32_t(b0[2*k]) | (uint32_t(b1[2*k]) << 8) | (uint32_t(b2[2*k]) << 16) | (uint32_t(b3[2*k]) << 24);
        intensities_[k] = uint32_t(b0[2*k+1]) | (uint32_t(b1[2*k+1]) << 8) | (uint32_t(b2[2*k+1]) << 16) | (uint32_t(b3[2*k+1]) << 24);
    }
#endif
}

// ---- The intensity correction. ----

// One value, clamped: the definition, for the calls whose factor can push a
// value out of [0, UINT32_MAX] (nonsensical AccumulationTime values only).
inline uint32_t correct_one_clamped(uint32_t v, double c)
{
    double x = double(v) * c + 0.5;
#if OPENTIMS_SIMD_X86
    x = x > 0.0 ? x : 0.0;               // also 0 for a NaN
    x = x < uint32_max ? x : uint32_max;
#else
    x = std::fmin(std::fmax(x, 0.0), uint32_max);
#endif
    return uint32_t(x);
}

// Whether clamping can change anything for this factor. If c >= 0 and
// UINT32_MAX * c + 0.5 rounds below UINT32_MAX, then for every v in
// [0, UINT32_MAX] the value v * c + 0.5 lies in [0.5, UINT32_MAX): rounding is
// monotone, so v * c <= UINT32_MAX * c after rounding too. Both clamps are
// then no-ops, exactly, and are left out of the loops. Real data has c close
// to 1 (100 / AccumulationTime).
inline bool needs_clamping(double c)
{
    return !(c >= 0.0) || !(uint32_max * c + 0.5 < uint32_max);
}

void correct_clamped(uint32_t* OPENTIMS_SIMD_RESTRICT v, std::size_t n, double c)
{
    for(std::size_t i = 0; i < n; i++)
        v[i] = correct_one_clamped(v[i], c);
}

// Unclamped, so free of branches: the compiler vectorises it where the target
// converts unsigned integers to and from doubles (AVX-512, AArch64), and
// otherwise makes it cheap scalar code.
void correct_unclamped_plain(uint32_t* OPENTIMS_SIMD_RESTRICT v, std::size_t n, double c)
{
    for(std::size_t i = 0; i < n; i++)
        v[i] = uint32_t(double(v[i]) * c + 0.5);
}

// std::experimental::simd for the correction where it measured ahead: from
// SSE4.1 on x86 (whose floor makes the conversion back to uint32 cheap), and
// on non-x86 targets. Plain SSE2 has neither unsigned conversions nor floor;
// there the vector version lost to scalar code.
#if OPENTIMS_SIMD_TS && (!OPENTIMS_SIMD_X86 || defined(__SSE4_1__))
#define OPENTIMS_SIMD_TS_CORRECT 1

namespace stdx = std::experimental;
// The native width of doubles, with the integer types rebound to that lane
// count. Not fixed_size_simd: libstdc++ keeps fixed_size masks as bitsets in
// general registers.
using VD = stdx::native_simd<double>;
constexpr std::size_t WD = VD::size();
using VDU = stdx::rebind_simd_t<uint32_t, VD>;
using VDI = stdx::rebind_simd_t<int32_t, VD>;

void correct_unclamped(uint32_t* v, std::size_t n, double c)
{
    std::size_t i = 0;
    for(; i + WD <= n; i += WD)
    {
        const VDU u(v + i, stdx::element_aligned);
#if OPENTIMS_SIMD_X86 && !defined(__AVX512F__)
        // Below AVX-512, x86 converts only signed int32 to and from doubles in
        // vectors. Both routes are exact: v ^ 2^31 as int32, plus 2^31, is
        // double(v); and x in [0.5, 2^32) has floor(x) - 2^31 in int32's range,
        // its truncation exact, and the sign flip back gives uint32_t(x).
        VD x = stdx::static_simd_cast<VD>(stdx::static_simd_cast<VDI>(u ^ 0x80000000u)) + two31;
        x = x * c + 0.5;
        const VDU r = stdx::static_simd_cast<VDU>(stdx::static_simd_cast<VDI>(stdx::floor(x) - two31)) ^ 0x80000000u;
#else
        const VD x = stdx::static_simd_cast<VD>(u) * c + 0.5;
        const VDU r = stdx::static_simd_cast<VDU>(x);
#endif
        r.copy_to(v + i, stdx::element_aligned);
    }
    correct_unclamped_plain(v + i, n - i, c);
}

#else
#define OPENTIMS_SIMD_TS_CORRECT 0

void correct_unclamped(uint32_t* v, std::size_t n, double c)
{
    correct_unclamped_plain(v, n, c);
}

#endif

// ---- Streaming stores. ----

#if OPENTIMS_SIMD_X86

// The widest vector of the level: aligned non-temporal stores need its alignment.
#if defined(__AVX512F__)
using SVec = __m512i;
inline SVec s_loadu(const void* p) { return _mm512_loadu_si512(p); }
inline void s_stream(void* p, SVec v) { _mm512_stream_si512(static_cast<SVec*>(p), v); }
inline SVec s_set32(uint32_t v) { return _mm512_set1_epi32(int(v)); }
inline SVec s_set64(uint64_t v) { return _mm512_set1_epi64((long long)v); }
#elif defined(__AVX__)
using SVec = __m256i;
inline SVec s_loadu(const void* p) { return _mm256_loadu_si256(static_cast<const SVec*>(p)); }
inline void s_stream(void* p, SVec v) { _mm256_stream_si256(static_cast<SVec*>(p), v); }
inline SVec s_set32(uint32_t v) { return _mm256_set1_epi32(int(v)); }
inline SVec s_set64(uint64_t v) { return _mm256_set1_epi64x((long long)v); }
#else
using SVec = __m128i;
inline SVec s_loadu(const void* p) { return _mm_loadu_si128(static_cast<const SVec*>(p)); }
inline void s_stream(void* p, SVec v) { _mm_stream_si128(static_cast<SVec*>(p), v); }
inline SVec s_set32(uint32_t v) { return _mm_set1_epi32(int(v)); }
inline SVec s_set64(uint64_t v) { return _mm_set1_epi64x((long long)v); }
#endif
constexpr std::size_t svec_bytes = sizeof(SVec);

inline bool s_aligned(const void* p) { return (reinterpret_cast<std::uintptr_t>(p) & (svec_bytes - 1)) == 0; }

void stream_copy32(uint32_t* dst, const uint32_t* src, std::size_t n)
{
    std::size_t i = 0;
    for(; i < n && !s_aligned(dst + i); i++)
        dst[i] = src[i];
    constexpr std::size_t step = svec_bytes / 4;
    for(; i + step <= n; i += step)
        s_stream(dst + i, s_loadu(src + i));
    for(; i < n; i++)
        dst[i] = src[i];
}

void stream_fill32(uint32_t* dst, uint32_t value, std::size_t n)
{
    std::size_t i = 0;
    for(; i < n && !s_aligned(dst + i); i++)
        dst[i] = value;
    constexpr std::size_t step = svec_bytes / 4;
    const SVec v = s_set32(value);
    for(; i + step <= n; i += step)
        s_stream(dst + i, v);
    for(; i < n; i++)
        dst[i] = value;
}

void stream_fill64(double* dst, double value, std::size_t n)
{
    std::size_t i = 0;
    for(; i < n && !s_aligned(dst + i); i++)
        dst[i] = value;
    constexpr std::size_t step = svec_bytes / 8;
    uint64_t bits;
    std::memcpy(&bits, &value, 8);
    const SVec v = s_set64(bits);
    for(; i + step <= n; i += step)
        s_stream(dst + i, v);
    for(; i < n; i++)
        dst[i] = value;
}

void stream_fence() { _mm_sfence(); }

#else  // no non-temporal stores: plain loops

void stream_copy32(uint32_t* dst, const uint32_t* src, std::size_t n)
{
    if(n > 0)
        std::memcpy(dst, src, n * 4);
}

void stream_fill32(uint32_t* OPENTIMS_SIMD_RESTRICT dst, uint32_t value, std::size_t n)
{
    for(std::size_t i = 0; i < n; i++)
        dst[i] = value;
}

void stream_fill64(double* OPENTIMS_SIMD_RESTRICT dst, double value, std::size_t n)
{
    for(std::size_t i = 0; i < n; i++)
        dst[i] = value;
}

void stream_fence() {}

#endif

void correct(uint32_t* v, std::size_t n, double c)
{
    if(needs_clamping(c))
        correct_clamped(v, n, c);
    else
        correct_unclamped(v, n, c);
}

constexpr const char* isa_name()
{
#if defined(__AVX512F__)
    return OPENTIMS_SIMD_TS_CORRECT ? "avx512" : "avx512 (plain loops)";
#elif defined(__AVX2__)
    return OPENTIMS_SIMD_TS_CORRECT ? "avx2" : "avx2 (plain loops)";
#elif defined(__SSE4_1__)
    return OPENTIMS_SIMD_TS_CORRECT ? "sse4" : "sse4 (plain loops)";
#elif OPENTIMS_SIMD_X86
    return "sse2 (plain loops)";
#elif defined(__aarch64__) || defined(__ARM_NEON) || defined(_M_ARM64)
    return OPENTIMS_SIMD_TS_CORRECT ? "neon" : "neon (plain loops)";
#else
    return OPENTIMS_SIMD_TS_CORRECT ? "simd" : "plain loops";
#endif
}

constexpr std::size_t lanes()
{
#if defined(__AVX512F__)
    return 16;
#elif defined(__AVX2__)
    return 8;
#elif OPENTIMS_SIMD_X86 || defined(__aarch64__) || defined(__ARM_NEON) || defined(_M_ARM64)
    return 4;
#else
    return 1;
#endif
}

}  // anonymous namespace

extern const DecodeKernels kernels;
extern const DecodeKernels kernels = { &unshuffle, &unshuffle_pairs, &correct,
                                       &stream_copy32, &stream_fill32, &stream_fill64, &stream_fence,
                                       isa_name(), lanes() };

}  // namespace OPENTIMS_SIMD_NS
}  // namespace opentims_simd

#undef OPENTIMS_SIMD_TS
#undef OPENTIMS_SIMD_TS_CORRECT
#undef OPENTIMS_SIMD_LITTLE_ENDIAN
#undef OPENTIMS_SIMD_X86
#undef OPENTIMS_SIMD_RESTRICT
