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

#if !OPENTIMS_SIMD_X86
#include <cmath>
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

// ---- Plain loops: the fallback without <experimental/simd>, and every tail. ----
// Written for the auto-vectoriser: no calls, no early exits, no aliasing.

void unshuffle_plain(uint32_t* OPENTIMS_SIMD_RESTRICT out,
                     const unsigned char* OPENTIMS_SIMD_RESTRICT b0,
                     const unsigned char* OPENTIMS_SIMD_RESTRICT b1,
                     const unsigned char* OPENTIMS_SIMD_RESTRICT b2,
                     const unsigned char* OPENTIMS_SIMD_RESTRICT b3,
                     std::size_t n)
{
    for(std::size_t i = 0; i < n; i++)
        out[i] = uint32_t(b0[i]) | (uint32_t(b1[i]) << 8) | (uint32_t(b2[i]) << 16) | (uint32_t(b3[i]) << 24);
}

inline uint32_t correct_one(uint32_t v, double c)
{
#if OPENTIMS_SIMD_X86
    // x86 before AVX-512 converts only signed 32-bit integers to and from
    // doubles in vectors, so go through int32 both ways. Both steps are exact:
    // the same bits as double(v) and uint32_t(x).
    double x = double(int32_t(v ^ 0x80000000u)) + two31;
    x = x * c + 0.5;
    x = x > 0.0 ? x : 0.0;               // also 0 for a NaN
    x = x < uint32_max ? x : uint32_max;
    const bool big = x >= two31;
    const double y = big ? x - two31 : x;  // exact, and in [0, 2^31)
    return uint32_t(int32_t(y)) | (big ? 0x80000000u : 0u);
#else
    // AArch64 converts unsigned directly, and fmaxnm/fminnm vectorise where
    // comparisons would not.
    const double x = double(v) * c + 0.5;
    return uint32_t(std::fmin(std::fmax(x, 0.0), uint32_max));
#endif
}

void correct_plain(uint32_t* OPENTIMS_SIMD_RESTRICT v, std::size_t n, double c)
{
    for(std::size_t i = 0; i < n; i++)
        v[i] = correct_one(v[i], c);
}

#if OPENTIMS_SIMD_TS

namespace stdx = std::experimental;
using VU = stdx::native_simd<uint32_t>;
constexpr std::size_t W = VU::size();
// The correction runs at the native width of doubles (half as many lanes as
// for words), with the integer types rebound to that lane count. Not
// fixed_size_simd<double, W>: libstdc++ keeps fixed_size masks as bitsets in
// general registers, and every where() then went through them (measured: the
// kernel 2.5x slower than scalar code on Piledriver).
using VD = stdx::native_simd<double>;
constexpr std::size_t WD = VD::size();
using VDU = stdx::rebind_simd_t<uint32_t, VD>;
using VDI = stdx::rebind_simd_t<int32_t, VD>;

void unshuffle(uint32_t* out, const char* c0, const char* c1, const char* c2, const char* c3, std::size_t n)
{
    const unsigned char* b0 = reinterpret_cast<const unsigned char*>(c0);
    const unsigned char* b1 = reinterpret_cast<const unsigned char*>(c1);
    const unsigned char* b2 = reinterpret_cast<const unsigned char*>(c2);
    const unsigned char* b3 = reinterpret_cast<const unsigned char*>(c3);
    std::size_t i = 0;
    // The TS has no shuffles: widen each plane's bytes to words on load, then
    // shift them into place.
    for(; i + W <= n; i += W)
    {
        const VU w = VU(b0 + i, stdx::element_aligned)
                   | (VU(b1 + i, stdx::element_aligned) << 8)
                   | (VU(b2 + i, stdx::element_aligned) << 16)
                   | (VU(b3 + i, stdx::element_aligned) << 24);
        w.copy_to(out + i, stdx::element_aligned);
    }
    unshuffle_plain(out + i, b0 + i, b1 + i, b2 + i, b3 + i, n - i);
}

void correct(uint32_t* v, std::size_t n, double c)
{
    std::size_t i = 0;
    for(; i + WD <= n; i += WD)
    {
        const VDU u(v + i, stdx::element_aligned);
#if OPENTIMS_SIMD_X86 && !defined(__AVX512F__)
        VD x = stdx::static_simd_cast<VD>(stdx::static_simd_cast<VDI>(u ^ 0x80000000u)) + two31;
#else
        VD x = stdx::static_simd_cast<VD>(u);
#endif
        x = x * c + 0.5;
        stdx::where(!(x > 0.0), x) = 0.0;  // also 0 for a NaN
        stdx::where(!(x < uint32_max), x) = uint32_max;
#if OPENTIMS_SIMD_X86 && !defined(__AVX512F__)
        // big is 0 or 2^31; the int32 conversions are exact.
        VD big(0.0);
        stdx::where(x >= two31, big) = two31;
        const VDU lo = stdx::static_simd_cast<VDU>(stdx::static_simd_cast<VDI>(x - big));
        const VDU hi = stdx::static_simd_cast<VDU>(stdx::static_simd_cast<VDI>(big * (1.0 / two31))) << 31;
        (lo | hi).copy_to(v + i, stdx::element_aligned);
#else
        stdx::static_simd_cast<VDU>(x).copy_to(v + i, stdx::element_aligned);
#endif
    }
    correct_plain(v + i, n - i, c);
}

#else  // !OPENTIMS_SIMD_TS

void unshuffle(uint32_t* out, const char* c0, const char* c1, const char* c2, const char* c3, std::size_t n)
{
    unshuffle_plain(out,
                    reinterpret_cast<const unsigned char*>(c0), reinterpret_cast<const unsigned char*>(c1),
                    reinterpret_cast<const unsigned char*>(c2), reinterpret_cast<const unsigned char*>(c3), n);
}

void correct(uint32_t* v, std::size_t n, double c)
{
    correct_plain(v, n, c);
}

#endif  // OPENTIMS_SIMD_TS

constexpr const char* isa_name()
{
#if defined(__AVX512F__)
    return OPENTIMS_SIMD_TS ? "avx512" : "avx512 (plain loops)";
#elif defined(__AVX2__)
    return OPENTIMS_SIMD_TS ? "avx2" : "avx2 (plain loops)";
#elif defined(__SSE4_1__)
    return OPENTIMS_SIMD_TS ? "sse4" : "sse4 (plain loops)";
#elif OPENTIMS_SIMD_X86
    return OPENTIMS_SIMD_TS ? "sse2" : "sse2 (plain loops)";
#elif defined(__aarch64__) || defined(__ARM_NEON) || defined(_M_ARM64)
    return OPENTIMS_SIMD_TS ? "neon" : "neon (plain loops)";
#else
    return OPENTIMS_SIMD_TS ? "simd" : "plain loops";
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
extern const DecodeKernels kernels = { &unshuffle, &correct, isa_name(), lanes() };

}  // namespace OPENTIMS_SIMD_NS
}  // namespace opentims_simd

#undef OPENTIMS_SIMD_TS
#undef OPENTIMS_SIMD_X86
#undef OPENTIMS_SIMD_RESTRICT
