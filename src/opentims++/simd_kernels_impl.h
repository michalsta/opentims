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
// Include nothing of the library here except simd_kernels.h, and instantiate no
// standard-library template (not even std::max): see that header for why.
// Every function is static, so nothing in here has a definition the linker
// could share with another level; only `kernels` is external.
//
// The kernels are intrinsics on x86 (SSE2 up to AVX-512) and AArch64, written
// from what measured fastest there - often the better of what GCC and Clang
// auto-vectorise the plain loop to, since each compiler wins somewhere and loses
// badly elsewhere (Clang leaves the byte interleave scalar below AVX2; GCC turns
// std::experimental::simd's correction into code twice as slow as its own
// vectorised loop on AArch64). Other targets get plain loops, and
// std::experimental::simd for the correction where the standard library has it.
// Defining OPENTIMS_SIMD_PLAIN forces the plain loops everywhere (to compare).

#include <cstddef>
#include <cstdint>
#include "simd_kernels.h"

#ifndef OPENTIMS_SIMD_NS
#error "define OPENTIMS_SIMD_NS before including simd_kernels_impl.h"
#endif

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define OPENTIMS_SIMD_LITTLE_ENDIAN 0
#else
#define OPENTIMS_SIMD_LITTLE_ENDIAN 1   // x86, AArch64, and MSVC's every target
#endif

#if (defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)) && !defined(_M_ARM64EC)
#define OPENTIMS_SIMD_X86 1
#else
#define OPENTIMS_SIMD_X86 0
#endif

// The instruction sets the kernels below are written for. MSVC predefines
// __AVX__, __AVX2__ and __AVX512*__ under /arch, but no __SSE4_1__.
#if !defined(OPENTIMS_SIMD_PLAIN) && OPENTIMS_SIMD_X86 && \
    (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#define OPENTIMS_SIMD_SSE2 1
#else
#define OPENTIMS_SIMD_SSE2 0
#endif
#if OPENTIMS_SIMD_SSE2 && (defined(__SSE4_1__) || defined(__AVX__))
#define OPENTIMS_SIMD_SSE41 1
#else
#define OPENTIMS_SIMD_SSE41 0
#endif
#if OPENTIMS_SIMD_SSE2 && defined(__AVX2__)
#define OPENTIMS_SIMD_AVX2 1
#else
#define OPENTIMS_SIMD_AVX2 0
#endif
#if OPENTIMS_SIMD_SSE2 && defined(__AVX512F__) && defined(__AVX512BW__)
#define OPENTIMS_SIMD_AVX512 1
#else
#define OPENTIMS_SIMD_AVX512 0
#endif
#if !defined(OPENTIMS_SIMD_PLAIN) && (defined(__aarch64__) || defined(_M_ARM64)) && !defined(_M_ARM64EC) && OPENTIMS_SIMD_LITTLE_ENDIAN
#define OPENTIMS_SIMD_NEON 1
#else
#define OPENTIMS_SIMD_NEON 0
#endif

// std::experimental::simd, for the correction on targets with neither.
#if !defined(OPENTIMS_SIMD_PLAIN) && !OPENTIMS_SIMD_X86 && !OPENTIMS_SIMD_NEON && defined(__has_include)
#if __has_include(<experimental/simd>)
#include <experimental/simd>
#endif
#endif
// libstdc++ defines this; libc++'s partial <experimental/simd> does not.
#if !defined(OPENTIMS_SIMD_PLAIN) && !OPENTIMS_SIMD_X86 && !OPENTIMS_SIMD_NEON && defined(__cpp_lib_experimental_parallel_simd)
#define OPENTIMS_SIMD_TS 1
#else
#define OPENTIMS_SIMD_TS 0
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
#if OPENTIMS_SIMD_NEON
#include <arm_neon.h>
#endif

// A multiply-add must not be fused: the levels with FMA would round
// differently from the ones without. The CMake build passes -ffp-contract=off
// to these TUs; Clang also honours this pragma. GCC's NEON multiply and add are
// plain vector arithmetic it may fuse without that flag (the R build has no
// way to pass it), so the NEON kernels also put a barrier between the two.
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
constexpr double two52 = 4503599627370496.0;

// ---- Un-shuffling. ----
// Every plane holds, per peak, the byte of its TOF delta and then the byte of
// its intensity: as 16-bit little-endian words, delta byte low, intensity byte
// high. So two planes give each value's low (or high) 16 bits with one mask,
// one shift and one OR, and two 16-bit unpacks make the 32-bit words: few
// shuffles, which most cores can do only one of per cycle.

inline void unshuffle_pairs_tail(uint32_t* deltas, uint32_t* intensities,
                                 const unsigned char* b0, const unsigned char* b1,
                                 const unsigned char* b2, const unsigned char* b3, std::size_t k, std::size_t n)
{
    for(; k < n; k++)
    {
        deltas[k] = uint32_t(b0[2*k]) | (uint32_t(b1[2*k]) << 8) | (uint32_t(b2[2*k]) << 16) | (uint32_t(b3[2*k]) << 24);
        intensities[k] = uint32_t(b0[2*k+1]) | (uint32_t(b1[2*k+1]) << 8) | (uint32_t(b2[2*k+1]) << 16) | (uint32_t(b3[2*k+1]) << 24);
    }
}

#if OPENTIMS_SIMD_SSE2
// 8 peaks: low and high 16-bit halves of 8 deltas and of 8 intensities.
inline void unshuffle8_sse2(uint32_t* d, uint32_t* v, const unsigned char* b0, const unsigned char* b1,
                            const unsigned char* b2, const unsigned char* b3, __m128i low_bytes)
{
    const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b0));
    const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b1));
    const __m128i p2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b2));
    const __m128i p3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b3));
    const __m128i dl = _mm_or_si128(_mm_and_si128(p0, low_bytes), _mm_slli_epi16(p1, 8));
    const __m128i vl = _mm_or_si128(_mm_srli_epi16(p0, 8), _mm_andnot_si128(low_bytes, p1));
    const __m128i dh = _mm_or_si128(_mm_and_si128(p2, low_bytes), _mm_slli_epi16(p3, 8));
    const __m128i vh = _mm_or_si128(_mm_srli_epi16(p2, 8), _mm_andnot_si128(low_bytes, p3));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(d), _mm_unpacklo_epi16(dl, dh));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 4), _mm_unpackhi_epi16(dl, dh));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(v), _mm_unpacklo_epi16(vl, vh));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(v + 4), _mm_unpackhi_epi16(vl, vh));
}
#endif

void unshuffle_pairs(uint32_t* deltas, uint32_t* intensities,
                     const char* c0, const char* c1, const char* c2, const char* c3, std::size_t n)
{
    const unsigned char* b0 = reinterpret_cast<const unsigned char*>(c0);
    const unsigned char* b1 = reinterpret_cast<const unsigned char*>(c1);
    const unsigned char* b2 = reinterpret_cast<const unsigned char*>(c2);
    const unsigned char* b3 = reinterpret_cast<const unsigned char*>(c3);
    std::size_t k = 0;
#if OPENTIMS_SIMD_AVX512
    // 32 peaks. The unpacks work within 128-bit lanes: the qword permutation
    // first puts words 4i..4i+3 and 16+4i.. into lane i, so they come out in order.
    // ternarylogic 0xEC: (a & c) | b; 0xDC: b | (a & ~c).
    const __m512i low_bytes = _mm512_set1_epi16(0x00FF);
    const __m512i order = _mm512_set_epi64(7, 3, 6, 2, 5, 1, 4, 0);
    for(; k + 32 <= n; k += 32)
    {
        const __m512i p0 = _mm512_loadu_si512(b0 + 2*k), p1 = _mm512_loadu_si512(b1 + 2*k);
        const __m512i p2 = _mm512_loadu_si512(b2 + 2*k), p3 = _mm512_loadu_si512(b3 + 2*k);
        const __m512i dl = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p0, _mm512_slli_epi16(p1, 8), low_bytes, 0xEC));
        const __m512i vl = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p1, _mm512_srli_epi16(p0, 8), low_bytes, 0xDC));
        const __m512i dh = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p2, _mm512_slli_epi16(p3, 8), low_bytes, 0xEC));
        const __m512i vh = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p3, _mm512_srli_epi16(p2, 8), low_bytes, 0xDC));
        _mm512_storeu_si512(deltas + k, _mm512_unpacklo_epi16(dl, dh));
        _mm512_storeu_si512(deltas + k + 16, _mm512_unpackhi_epi16(dl, dh));
        _mm512_storeu_si512(intensities + k, _mm512_unpacklo_epi16(vl, vh));
        _mm512_storeu_si512(intensities + k + 16, _mm512_unpackhi_epi16(vl, vh));
    }
#elif OPENTIMS_SIMD_AVX2
    // 16 peaks; the same lane fix-up with qwords 0, 2, 1, 3.
    const __m256i low_bytes = _mm256_set1_epi16(0x00FF);
    for(; k + 16 <= n; k += 16)
    {
        const __m256i p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b0 + 2*k));
        const __m256i p1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b1 + 2*k));
        const __m256i p2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b2 + 2*k));
        const __m256i p3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b3 + 2*k));
        const __m256i dl = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_and_si256(p0, low_bytes), _mm256_slli_epi16(p1, 8)), 0xD8);
        const __m256i vl = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_srli_epi16(p0, 8), _mm256_andnot_si256(low_bytes, p1)), 0xD8);
        const __m256i dh = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_and_si256(p2, low_bytes), _mm256_slli_epi16(p3, 8)), 0xD8);
        const __m256i vh = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_srli_epi16(p2, 8), _mm256_andnot_si256(low_bytes, p3)), 0xD8);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(deltas + k), _mm256_unpacklo_epi16(dl, dh));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(deltas + k + 8), _mm256_unpackhi_epi16(dl, dh));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k), _mm256_unpacklo_epi16(vl, vh));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k + 8), _mm256_unpackhi_epi16(vl, vh));
    }
#elif OPENTIMS_SIMD_SSE2
    // 16 peaks a step (two independent halves: measured ahead of one).
    const __m128i low_bytes = _mm_set1_epi16(0x00FF);
    for(; k + 16 <= n; k += 16)
    {
        unshuffle8_sse2(deltas + k, intensities + k, b0 + 2*k, b1 + 2*k, b2 + 2*k, b3 + 2*k, low_bytes);
        unshuffle8_sse2(deltas + k + 8, intensities + k + 8, b0 + 2*k + 16, b1 + 2*k + 16, b2 + 2*k + 16, b3 + 2*k + 16, low_bytes);
    }
#elif OPENTIMS_SIMD_NEON
    // 8 peaks: the 16-bit halves by shift-and-insert, then zips into words
    // (ahead of ld2/st4, which are slow on Apple cores).
    for(; k + 8 <= n; k += 8)
    {
        const uint16x8_t p0 = vreinterpretq_u16_u8(vld1q_u8(b0 + 2*k)), p1 = vreinterpretq_u16_u8(vld1q_u8(b1 + 2*k));
        const uint16x8_t p2 = vreinterpretq_u16_u8(vld1q_u8(b2 + 2*k)), p3 = vreinterpretq_u16_u8(vld1q_u8(b3 + 2*k));
        const uint16x8_t dl = vsliq_n_u16(p0, p1, 8), dh = vsliq_n_u16(p2, p3, 8);   // p0's low byte, p1's above it
        const uint16x8_t vl = vsriq_n_u16(p1, p0, 8), vh = vsriq_n_u16(p3, p2, 8);   // p1's high byte, p0's below it
        vst1q_u16(reinterpret_cast<uint16_t*>(deltas + k), vzip1q_u16(dl, dh));
        vst1q_u16(reinterpret_cast<uint16_t*>(deltas + k + 4), vzip2q_u16(dl, dh));
        vst1q_u16(reinterpret_cast<uint16_t*>(intensities + k), vzip1q_u16(vl, vh));
        vst1q_u16(reinterpret_cast<uint16_t*>(intensities + k + 4), vzip2q_u16(vl, vh));
    }
#endif
    unshuffle_pairs_tail(deltas, intensities, b0, b1, b2, b3, k, n);
}

// Single words (not used by the decoder): a plain loop.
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

#if OPENTIMS_SIMD_NEON
// Keeps the compiler from fusing a multiply into the add that follows it.
inline float64x2_t opaque(float64x2_t x)
{
#if defined(__GNUC__)
    __asm__("" : "+w"(x));
#endif
    return x;
}
#endif

// ---- The intensity correction. ----

// One value, clamped: the definition.
inline uint32_t correct_one_clamped(uint32_t v, double c)
{
    double x = mul_unfused(double(v), c) + 0.5;
#if OPENTIMS_SIMD_X86
    x = x > 0.0 ? x : 0.0;               // also 0 for a NaN
    x = x < uint32_max ? x : uint32_max;
#else
    x = std::fmin(std::fmax(x, 0.0), uint32_max);
#endif
    return uint32_t(x);
}

// Whether clamping can change anything for values up to `top`. If c >= 0 and
// top * c + 0.5 rounds below UINT32_MAX, then for every v in [0, top] the value
// v * c + 0.5 lies in [0.5, UINT32_MAX): rounding is monotone, so v * c <=
// top * c after rounding too. Both clamps are then no-ops, exactly, and are
// left out. With top = UINT32_MAX this holds for any factor below 1; real
// intensities are far below UINT32_MAX, so with the chunk's largest value it
// holds for any sane factor (e.g. 2, from a 50 ms accumulation).
inline bool needs_clamping(double c, double top)
{
    return !(c >= 0.0) || !(mul_unfused(top, c) + 0.5 < uint32_max);
}

void correct_clamped(uint32_t* OPENTIMS_SIMD_RESTRICT v, std::size_t n, double c)
{
    for(std::size_t i = 0; i < n; i++)
        v[i] = correct_one_clamped(v[i], c);
}

#if !OPENTIMS_SIMD_NEON   // there the saturating kernel below needs no unclamped variant
void correct_unclamped_plain(uint32_t* OPENTIMS_SIMD_RESTRICT v, std::size_t n, double c)
{
    for(std::size_t i = 0; i < n; i++)
        v[i] = uint32_t(mul_unfused(double(v[i]), c) + 0.5);
}
#endif

#if OPENTIMS_SIMD_SSE41
uint32_t max_value(const uint32_t* v, std::size_t n)
{
    std::size_t i = 0;
#if OPENTIMS_SIMD_AVX512
    __m512i m = _mm512_setzero_si512();
    for(; i + 16 <= n; i += 16)
        m = _mm512_max_epu32(m, _mm512_loadu_si512(v + i));
    uint32_t r = _mm512_reduce_max_epu32(m);
#else
#if OPENTIMS_SIMD_AVX2
    __m256i w = _mm256_setzero_si256();
    for(; i + 8 <= n; i += 8)
        w = _mm256_max_epu32(w, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(v + i)));
    __m128i m = _mm_max_epu32(_mm256_castsi256_si128(w), _mm256_extracti128_si256(w, 1));
#else
    __m128i m = _mm_setzero_si128();
    for(; i + 4 <= n; i += 4)
        m = _mm_max_epu32(m, _mm_loadu_si128(reinterpret_cast<const __m128i*>(v + i)));
#endif
    m = _mm_max_epu32(m, _mm_shuffle_epi32(m, 0x4E));
    m = _mm_max_epu32(m, _mm_shuffle_epi32(m, 0xB1));
    uint32_t r = uint32_t(_mm_cvtsi128_si32(m));
#endif
    for(; i < n; i++)
        r = v[i] > r ? v[i] : r;
    return r;
}

// Unclamped. Below AVX-512, x86 converts only signed int32 to and from doubles
// in vectors. Both routes are exact: v ^ 2^31 as int32, plus 2^31, is
// double(v); and x in [0.5, 2^32) has floor(x) - 2^31 in int32's range, its
// truncation exact, and the sign flip back gives uint32_t(x).
void correct_unclamped(uint32_t* v, std::size_t n, double c)
{
    std::size_t i = 0;
#if OPENTIMS_SIMD_AVX512
    const __m512d cc = _mm512_set1_pd(c), half = _mm512_set1_pd(0.5);
    for(; i + 16 <= n; i += 16)
    {
        __m512d x = _mm512_cvtepu32_pd(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(v + i)));
        __m512d y = _mm512_cvtepu32_pd(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(v + i + 8)));
        x = _mm512_add_pd(_mm512_mul_pd(x, cc), half);
        y = _mm512_add_pd(_mm512_mul_pd(y, cc), half);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(v + i), _mm512_cvttpd_epu32(x));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(v + i + 8), _mm512_cvttpd_epu32(y));
    }
#elif OPENTIMS_SIMD_AVX2
    const __m128i flip = _mm_set1_epi32(int(0x80000000u));
    const __m256d cc = _mm256_set1_pd(c), half = _mm256_set1_pd(0.5), t31 = _mm256_set1_pd(two31);
    for(; i + 8 <= n; i += 8)
    {
        __m256d x = _mm256_add_pd(_mm256_cvtepi32_pd(_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(v + i)), flip)), t31);
        __m256d y = _mm256_add_pd(_mm256_cvtepi32_pd(_mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(v + i + 4)), flip)), t31);
        x = _mm256_sub_pd(_mm256_floor_pd(_mm256_add_pd(_mm256_mul_pd(x, cc), half)), t31);
        y = _mm256_sub_pd(_mm256_floor_pd(_mm256_add_pd(_mm256_mul_pd(y, cc), half)), t31);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v + i), _mm_xor_si128(_mm256_cvttpd_epi32(x), flip));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v + i + 4), _mm_xor_si128(_mm256_cvttpd_epi32(y), flip));
    }
#else
    const __m128i flip = _mm_set1_epi32(int(0x80000000u));
    const __m128d cc = _mm_set1_pd(c), half = _mm_set1_pd(0.5), t31 = _mm_set1_pd(two31);
    for(; i + 4 <= n; i += 4)
    {
        const __m128i u = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(v + i)), flip);
        __m128d x = _mm_add_pd(_mm_cvtepi32_pd(u), t31);
        __m128d y = _mm_add_pd(_mm_cvtepi32_pd(_mm_shuffle_epi32(u, 0xEE)), t31);
        x = _mm_sub_pd(_mm_floor_pd(_mm_add_pd(_mm_mul_pd(x, cc), half)), t31);
        y = _mm_sub_pd(_mm_floor_pd(_mm_add_pd(_mm_mul_pd(y, cc), half)), t31);
        const __m128i r = _mm_unpacklo_epi64(_mm_cvttpd_epi32(x), _mm_cvttpd_epi32(y));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v + i), _mm_xor_si128(r, flip));
    }
#endif
    correct_unclamped_plain(v + i, n - i, c);
}

void correct(uint32_t* v, std::size_t n, double c)
{
    if(!needs_clamping(c, uint32_max) || !needs_clamping(c, double(max_value(v, n))))
        correct_unclamped(v, n, c);
    else
        correct_clamped(v, n, c);
}

#elif OPENTIMS_SIMD_NEON
// The conversion to uint64 saturates (negatives and NaN to 0) and the narrowing
// to uint32 saturates too: together, exactly the clamped definition, at no cost.
void correct(uint32_t* v, std::size_t n, double c)
{
    std::size_t i = 0;
    const float64x2_t cc = vdupq_n_f64(c), half = vdupq_n_f64(0.5);
    for(; i + 4 <= n; i += 4)
    {
        const uint32x4_t u = vld1q_u32(v + i);
        float64x2_t x = vcvtq_f64_u64(vmovl_u32(vget_low_u32(u)));
        float64x2_t y = vcvtq_f64_u64(vmovl_high_u32(u));
        x = vaddq_f64(opaque(vmulq_f64(x, cc)), half);
        y = vaddq_f64(opaque(vmulq_f64(y, cc)), half);
        vst1q_u32(v + i, vqmovn_high_u64(vqmovn_u64(vcvtq_u64_f64(x)), vcvtq_u64_f64(y)));
    }
    correct_clamped(v + i, n - i, c);
}

#elif OPENTIMS_SIMD_TS
namespace stdx = std::experimental;
// The native width of doubles, with the integer type rebound to that lane
// count. Not fixed_size_simd: libstdc++ keeps fixed_size masks as bitsets in
// general registers.
using VD = stdx::native_simd<double>;
constexpr std::size_t WD = VD::size();
using VDU = stdx::rebind_simd_t<uint32_t, VD>;

void correct_unclamped(uint32_t* v, std::size_t n, double c)
{
    std::size_t i = 0;
    for(; i + WD <= n; i += WD)
    {
        const VD x = stdx::static_simd_cast<VD>(VDU(v + i, stdx::element_aligned)) * c + 0.5;
        stdx::static_simd_cast<VDU>(x).copy_to(v + i, stdx::element_aligned);
    }
    correct_unclamped_plain(v + i, n - i, c);
}

void correct(uint32_t* v, std::size_t n, double c)
{
    if(needs_clamping(c, uint32_max))
        correct_clamped(v, n, c);
    else
        correct_unclamped(v, n, c);
}

#else
// Plain SSE2 among others: no vector floor, and finding the largest value
// first cost more than it saved.
void correct(uint32_t* v, std::size_t n, double c)
{
    if(needs_clamping(c, uint32_max))
        correct_clamped(v, n, c);
    else
        correct_unclamped_plain(v, n, c);
}
#endif

// ---- Un-shuffling and correcting in one go. ----
// unshuffle_pairs, then correct on the intensities, without storing them in
// between: each vector of intensities is corrected in registers. Clamped every
// time, as the definition says, by a max and a min per vector: cheaper than the
// pass over the values that correct makes to see whether clamping can act.
// max(x, 0) is x > 0 ? x : 0 (0 for a NaN) and min(x, top) is x < top ? x : top,
// with x86's operand order, exactly correct_one_clamped's two comparisons.

#if OPENTIMS_SIMD_AVX512
inline __m256i correct8_clamped(__m256i u, __m512d cc, __m512d half, __m512d zero, __m512d top)
{
    __m512d x = _mm512_add_pd(_mm512_mul_pd(_mm512_cvtepu32_pd(u), cc), half);
    x = _mm512_min_pd(_mm512_max_pd(x, zero), top);
    return _mm512_cvttpd_epu32(x);
}
#elif OPENTIMS_SIMD_SSE41
// 4 values. As in correct_unclamped: the sign flip makes uint32 <-> int32
// exact; x in [0, UINT32_MAX] after the clamps, so floor(x) - 2^31 fits int32.
inline __m128i correct4_clamped(__m128i u, __m128d cc, __m128d half, __m128d zero, __m128d top,
                                __m128d t31, __m128i flip)
{
    const __m128i s = _mm_xor_si128(u, flip);
    __m128d x = _mm_add_pd(_mm_cvtepi32_pd(s), t31);
    __m128d y = _mm_add_pd(_mm_cvtepi32_pd(_mm_shuffle_epi32(s, 0xEE)), t31);
    x = _mm_add_pd(_mm_mul_pd(x, cc), half);
    y = _mm_add_pd(_mm_mul_pd(y, cc), half);
    x = _mm_sub_pd(_mm_floor_pd(_mm_min_pd(_mm_max_pd(x, zero), top)), t31);
    y = _mm_sub_pd(_mm_floor_pd(_mm_min_pd(_mm_max_pd(y, zero), top)), t31);
    return _mm_xor_si128(_mm_unpacklo_epi64(_mm_cvttpd_epi32(x), _mm_cvttpd_epi32(y)), flip);
}
#endif
#if OPENTIMS_SIMD_AVX2 && !OPENTIMS_SIMD_AVX512
inline __m256i correct8_clamped(__m256i u, __m256d cc, __m256d half, __m256d zero, __m256d top,
                                __m256d t31, __m256i flip)
{
    const __m256i s = _mm256_xor_si256(u, flip);
    __m256d x = _mm256_add_pd(_mm256_cvtepi32_pd(_mm256_castsi256_si128(s)), t31);
    __m256d y = _mm256_add_pd(_mm256_cvtepi32_pd(_mm256_extracti128_si256(s, 1)), t31);
    x = _mm256_add_pd(_mm256_mul_pd(x, cc), half);
    y = _mm256_add_pd(_mm256_mul_pd(y, cc), half);
    x = _mm256_sub_pd(_mm256_floor_pd(_mm256_min_pd(_mm256_max_pd(x, zero), top)), t31);
    y = _mm256_sub_pd(_mm256_floor_pd(_mm256_min_pd(_mm256_max_pd(y, zero), top)), t31);
    const __m256i r = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm256_cvttpd_epi32(x)), _mm256_cvttpd_epi32(y), 1);
    return _mm256_xor_si256(r, flip);
}
#endif
#if OPENTIMS_SIMD_NEON
// The saturating conversions clamp, as in correct.
inline uint32x4_t correct4_clamped(uint32x4_t u, float64x2_t cc, float64x2_t half)
{
    float64x2_t x = vcvtq_f64_u64(vmovl_u32(vget_low_u32(u)));
    float64x2_t y = vcvtq_f64_u64(vmovl_high_u32(u));
    x = vaddq_f64(opaque(vmulq_f64(x, cc)), half);
    y = vaddq_f64(opaque(vmulq_f64(y, cc)), half);
    return vqmovn_high_u64(vqmovn_u64(vcvtq_u64_f64(x)), vcvtq_u64_f64(y));
}
#endif

void unshuffle_correct(uint32_t* deltas, uint32_t* intensities,
                       const char* c0, const char* c1, const char* c2, const char* c3, std::size_t n, double c)
{
#if OPENTIMS_SIMD_SSE41 || OPENTIMS_SIMD_NEON
    const unsigned char* b0 = reinterpret_cast<const unsigned char*>(c0);
    const unsigned char* b1 = reinterpret_cast<const unsigned char*>(c1);
    const unsigned char* b2 = reinterpret_cast<const unsigned char*>(c2);
    const unsigned char* b3 = reinterpret_cast<const unsigned char*>(c3);
    std::size_t k = 0;
#if OPENTIMS_SIMD_AVX512
    const __m512i low_bytes = _mm512_set1_epi16(0x00FF);
    const __m512i order = _mm512_set_epi64(7, 3, 6, 2, 5, 1, 4, 0);
    const __m512d cc = _mm512_set1_pd(c), half = _mm512_set1_pd(0.5), zero = _mm512_setzero_pd(), top = _mm512_set1_pd(uint32_max);
    for(; k + 32 <= n; k += 32)
    {
        const __m512i p0 = _mm512_loadu_si512(b0 + 2*k), p1 = _mm512_loadu_si512(b1 + 2*k);
        const __m512i p2 = _mm512_loadu_si512(b2 + 2*k), p3 = _mm512_loadu_si512(b3 + 2*k);
        const __m512i dl = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p0, _mm512_slli_epi16(p1, 8), low_bytes, 0xEC));
        const __m512i vl = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p1, _mm512_srli_epi16(p0, 8), low_bytes, 0xDC));
        const __m512i dh = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p2, _mm512_slli_epi16(p3, 8), low_bytes, 0xEC));
        const __m512i vh = _mm512_permutexvar_epi64(order, _mm512_ternarylogic_epi64(p3, _mm512_srli_epi16(p2, 8), low_bytes, 0xDC));
        _mm512_storeu_si512(deltas + k, _mm512_unpacklo_epi16(dl, dh));
        _mm512_storeu_si512(deltas + k + 16, _mm512_unpackhi_epi16(dl, dh));
        const __m512i v0 = _mm512_unpacklo_epi16(vl, vh), v1 = _mm512_unpackhi_epi16(vl, vh);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k), correct8_clamped(_mm512_castsi512_si256(v0), cc, half, zero, top));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k + 8), correct8_clamped(_mm512_extracti64x4_epi64(v0, 1), cc, half, zero, top));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k + 16), correct8_clamped(_mm512_castsi512_si256(v1), cc, half, zero, top));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k + 24), correct8_clamped(_mm512_extracti64x4_epi64(v1, 1), cc, half, zero, top));
    }
#elif OPENTIMS_SIMD_AVX2
    const __m256i low_bytes = _mm256_set1_epi16(0x00FF);
    const __m256i flip = _mm256_set1_epi32(int(0x80000000u));
    const __m256d cc = _mm256_set1_pd(c), half = _mm256_set1_pd(0.5), zero = _mm256_setzero_pd(),
                  top = _mm256_set1_pd(uint32_max), t31 = _mm256_set1_pd(two31);
    for(; k + 16 <= n; k += 16)
    {
        const __m256i p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b0 + 2*k));
        const __m256i p1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b1 + 2*k));
        const __m256i p2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b2 + 2*k));
        const __m256i p3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b3 + 2*k));
        const __m256i dl = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_and_si256(p0, low_bytes), _mm256_slli_epi16(p1, 8)), 0xD8);
        const __m256i vl = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_srli_epi16(p0, 8), _mm256_andnot_si256(low_bytes, p1)), 0xD8);
        const __m256i dh = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_and_si256(p2, low_bytes), _mm256_slli_epi16(p3, 8)), 0xD8);
        const __m256i vh = _mm256_permute4x64_epi64(_mm256_or_si256(_mm256_srli_epi16(p2, 8), _mm256_andnot_si256(low_bytes, p3)), 0xD8);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(deltas + k), _mm256_unpacklo_epi16(dl, dh));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(deltas + k + 8), _mm256_unpackhi_epi16(dl, dh));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k),
                            correct8_clamped(_mm256_unpacklo_epi16(vl, vh), cc, half, zero, top, t31, flip));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(intensities + k + 8),
                            correct8_clamped(_mm256_unpackhi_epi16(vl, vh), cc, half, zero, top, t31, flip));
    }
#elif OPENTIMS_SIMD_SSE41
    const __m128i low_bytes = _mm_set1_epi16(0x00FF);
    const __m128i flip = _mm_set1_epi32(int(0x80000000u));
    const __m128d cc = _mm_set1_pd(c), half = _mm_set1_pd(0.5), zero = _mm_setzero_pd(),
                  top = _mm_set1_pd(uint32_max), t31 = _mm_set1_pd(two31);
    for(; k + 8 <= n; k += 8)
    {
        const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b0 + 2*k));
        const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b1 + 2*k));
        const __m128i p2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b2 + 2*k));
        const __m128i p3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b3 + 2*k));
        const __m128i dl = _mm_or_si128(_mm_and_si128(p0, low_bytes), _mm_slli_epi16(p1, 8));
        const __m128i vl = _mm_or_si128(_mm_srli_epi16(p0, 8), _mm_andnot_si128(low_bytes, p1));
        const __m128i dh = _mm_or_si128(_mm_and_si128(p2, low_bytes), _mm_slli_epi16(p3, 8));
        const __m128i vh = _mm_or_si128(_mm_srli_epi16(p2, 8), _mm_andnot_si128(low_bytes, p3));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(deltas + k), _mm_unpacklo_epi16(dl, dh));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(deltas + k + 4), _mm_unpackhi_epi16(dl, dh));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(intensities + k),
                         correct4_clamped(_mm_unpacklo_epi16(vl, vh), cc, half, zero, top, t31, flip));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(intensities + k + 4),
                         correct4_clamped(_mm_unpackhi_epi16(vl, vh), cc, half, zero, top, t31, flip));
    }
#else   // NEON
    const float64x2_t cc = vdupq_n_f64(c), half = vdupq_n_f64(0.5);
    for(; k + 8 <= n; k += 8)
    {
        const uint16x8_t p0 = vreinterpretq_u16_u8(vld1q_u8(b0 + 2*k)), p1 = vreinterpretq_u16_u8(vld1q_u8(b1 + 2*k));
        const uint16x8_t p2 = vreinterpretq_u16_u8(vld1q_u8(b2 + 2*k)), p3 = vreinterpretq_u16_u8(vld1q_u8(b3 + 2*k));
        const uint16x8_t dl = vsliq_n_u16(p0, p1, 8), dh = vsliq_n_u16(p2, p3, 8);
        const uint16x8_t vl = vsriq_n_u16(p1, p0, 8), vh = vsriq_n_u16(p3, p2, 8);
        vst1q_u16(reinterpret_cast<uint16_t*>(deltas + k), vzip1q_u16(dl, dh));
        vst1q_u16(reinterpret_cast<uint16_t*>(deltas + k + 4), vzip2q_u16(dl, dh));
        vst1q_u32(intensities + k, correct4_clamped(vreinterpretq_u32_u16(vzip1q_u16(vl, vh)), cc, half));
        vst1q_u32(intensities + k + 4, correct4_clamped(vreinterpretq_u32_u16(vzip2q_u16(vl, vh)), cc, half));
    }
#endif
    unshuffle_pairs_tail(deltas, intensities, b0, b1, b2, b3, k, n);
    correct_clamped(intensities + k, n - k, c);
#else
    unshuffle_pairs(deltas, intensities, c0, c1, c2, c3, n);
    correct(intensities, n, c);
#endif
}

// ---- The open-source converters: y = intercept + slope * x, squared for m/z
// (sqrt(m/z) is linear in TOF), 1/K0 as it is. ----
// Converting uint32 to double is exact on every route, and nothing is fused,
// so every level, on x86 and ARM alike, gives the bits of the plain expression
// evaluated without FMA. The scalar tails use mul_unfused, as R builds this file
// without -ffp-contract=off.

template<bool Square>
inline double affine_one(double x, double intercept, double slope)
{
    const double y = intercept + mul_unfused(slope, x);
    return Square ? y * y : y;
}

template<bool Square>
void affine_u32(double* out, const uint32_t* in, std::size_t n, double intercept, double slope)
{
    std::size_t i = 0;
#if OPENTIMS_SIMD_AVX512
    const __m512d ic = _mm512_set1_pd(intercept), sl = _mm512_set1_pd(slope);
    for(; i + 32 <= n; i += 32)
        for(std::size_t q = 0; q < 32; q += 8)
        {
            __m512d x = _mm512_add_pd(ic, _mm512_mul_pd(sl, _mm512_cvtepu32_pd(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + i + q)))));
            if constexpr(Square) x = _mm512_mul_pd(x, x);
            _mm512_storeu_pd(out + i + q, x);
        }
#elif OPENTIMS_SIMD_AVX2
    // Zero-extended to 64 bits, the exponent of 2^52 ORed in, 2^52 subtracted.
    const __m256d ic = _mm256_set1_pd(intercept), sl = _mm256_set1_pd(slope), t52 = _mm256_set1_pd(two52);
    const __m256i t52_bits = _mm256_castpd_si256(t52);
    for(; i + 16 <= n; i += 16)
        for(std::size_t q = 0; q < 16; q += 4)
        {
            const __m128i t = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i + q));
            const __m256d u = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_or_si256(_mm256_cvtepu32_epi64(t), t52_bits)), t52);
            __m256d x = _mm256_add_pd(ic, _mm256_mul_pd(sl, u));
            if constexpr(Square) x = _mm256_mul_pd(x, x);
            _mm256_storeu_pd(out + i + q, x);
        }
#elif OPENTIMS_SIMD_SSE2
    const __m128d ic = _mm_set1_pd(intercept), sl = _mm_set1_pd(slope), t52 = _mm_set1_pd(two52);
    const __m128i exponent = _mm_set1_epi32(0x43300000);
    for(; i + 8 <= n; i += 8)
        for(std::size_t q = 0; q < 8; q += 4)
        {
            const __m128i t = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i + q));
            __m128d x = _mm_sub_pd(_mm_castsi128_pd(_mm_unpacklo_epi32(t, exponent)), t52);
            __m128d y = _mm_sub_pd(_mm_castsi128_pd(_mm_unpackhi_epi32(t, exponent)), t52);
            x = _mm_add_pd(ic, _mm_mul_pd(sl, x));
            y = _mm_add_pd(ic, _mm_mul_pd(sl, y));
            if constexpr(Square) { x = _mm_mul_pd(x, x); y = _mm_mul_pd(y, y); }
            _mm_storeu_pd(out + i + q, x);
            _mm_storeu_pd(out + i + q + 2, y);
        }
#elif OPENTIMS_SIMD_NEON
    const float64x2_t ic = vdupq_n_f64(intercept), sl = vdupq_n_f64(slope);
    for(; i + 4 <= n; i += 4)
    {
        const uint32x4_t t = vld1q_u32(in + i);
        float64x2_t x = vaddq_f64(ic, opaque(vmulq_f64(sl, vcvtq_f64_u64(vmovl_u32(vget_low_u32(t))))));
        float64x2_t y = vaddq_f64(ic, opaque(vmulq_f64(sl, vcvtq_f64_u64(vmovl_high_u32(t)))));
        if constexpr(Square) { x = vmulq_f64(x, x); y = vmulq_f64(y, y); }
        vst1q_f64(out + i, x);
        vst1q_f64(out + i + 2, y);
    }
#endif
    for(; i < n; i++)
        out[i] = affine_one<Square>(double(in[i]), intercept, slope);
}

template<bool Square>
void affine_f64(double* out, const double* in, std::size_t n, double intercept, double slope)
{
    std::size_t i = 0;
#if OPENTIMS_SIMD_AVX512
    const __m512d ic = _mm512_set1_pd(intercept), sl = _mm512_set1_pd(slope);
    for(; i + 16 <= n; i += 16)
        for(std::size_t q = 0; q < 16; q += 8)
        {
            __m512d x = _mm512_add_pd(ic, _mm512_mul_pd(sl, _mm512_loadu_pd(in + i + q)));
            if constexpr(Square) x = _mm512_mul_pd(x, x);
            _mm512_storeu_pd(out + i + q, x);
        }
#elif OPENTIMS_SIMD_AVX2
    const __m256d ic = _mm256_set1_pd(intercept), sl = _mm256_set1_pd(slope);
    for(; i + 8 <= n; i += 8)
        for(std::size_t q = 0; q < 8; q += 4)
        {
            __m256d x = _mm256_add_pd(ic, _mm256_mul_pd(sl, _mm256_loadu_pd(in + i + q)));
            if constexpr(Square) x = _mm256_mul_pd(x, x);
            _mm256_storeu_pd(out + i + q, x);
        }
#elif OPENTIMS_SIMD_SSE2
    const __m128d ic = _mm_set1_pd(intercept), sl = _mm_set1_pd(slope);
    for(; i + 4 <= n; i += 4)
        for(std::size_t q = 0; q < 4; q += 2)
        {
            __m128d x = _mm_add_pd(ic, _mm_mul_pd(sl, _mm_loadu_pd(in + i + q)));
            if constexpr(Square) x = _mm_mul_pd(x, x);
            _mm_storeu_pd(out + i + q, x);
        }
#elif OPENTIMS_SIMD_NEON
    const float64x2_t ic = vdupq_n_f64(intercept), sl = vdupq_n_f64(slope);
    for(; i + 4 <= n; i += 4)
    {
        float64x2_t x = vaddq_f64(ic, opaque(vmulq_f64(sl, vld1q_f64(in + i))));
        float64x2_t y = vaddq_f64(ic, opaque(vmulq_f64(sl, vld1q_f64(in + i + 2))));
        if constexpr(Square) { x = vmulq_f64(x, x); y = vmulq_f64(y, y); }
        vst1q_f64(out + i, x);
        vst1q_f64(out + i + 2, y);
    }
#endif
    for(; i < n; i++)
        out[i] = affine_one<Square>(in[i], intercept, slope);
}

void tof_to_mz(double* mz, const uint32_t* tofs, std::size_t n, double intercept, double slope)
{
    affine_u32<true>(mz, tofs, n, intercept, slope);
}

void tof_to_mz_f64(double* mz, const double* tofs, std::size_t n, double intercept, double slope)
{
    affine_f64<true>(mz, tofs, n, intercept, slope);
}

void scan_to_im(double* im, const uint32_t* scans, std::size_t n, double intercept, double slope)
{
    affine_u32<false>(im, scans, n, intercept, slope);
}

void scan_to_im_f64(double* im, const double* scans, std::size_t n, double intercept, double slope)
{
    affine_f64<false>(im, scans, n, intercept, slope);
}

// ---- Running sums: v[i] = start + v[0] + ... + v[i], modulo 2^32. ----
// The serial chain becomes one vector add per 4 values: within a vector, two
// shifted adds; across vectors, the last lane carried.

uint32_t prefix_sum(uint32_t* v, std::size_t n, uint32_t start)
{
    std::size_t i = 0;
#if OPENTIMS_SIMD_SSE2
    __m128i carry = _mm_set1_epi32(int(start));
    for(; i + 4 <= n; i += 4)
    {
        __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(v + i));
        x = _mm_add_epi32(x, _mm_slli_si128(x, 4));
        x = _mm_add_epi32(x, _mm_slli_si128(x, 8));
        x = _mm_add_epi32(x, carry);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v + i), x);
        carry = _mm_shuffle_epi32(x, 0xFF);
    }
    start = uint32_t(_mm_cvtsi128_si32(carry));
#elif OPENTIMS_SIMD_NEON
    uint32x4_t carry = vdupq_n_u32(start);
    const uint32x4_t zero = vdupq_n_u32(0);
    for(; i + 4 <= n; i += 4)
    {
        uint32x4_t x = vld1q_u32(v + i);
        x = vaddq_u32(x, vextq_u32(zero, x, 3));
        x = vaddq_u32(x, vextq_u32(zero, x, 2));
        x = vaddq_u32(x, carry);
        vst1q_u32(v + i, x);
        carry = vdupq_laneq_u32(x, 3);
    }
    start = vgetq_lane_u32(carry, 0);
#endif
    for(; i < n; i++)
    {
        start += v[i];
        v[i] = start;
    }
    return start;
}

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

constexpr const char* isa_name()
{
#if OPENTIMS_SIMD_AVX512
    return "avx512";
#elif OPENTIMS_SIMD_AVX2
    return "avx2";
#elif OPENTIMS_SIMD_SSE41
    return "sse4";
#elif OPENTIMS_SIMD_SSE2
    return "sse2";
#elif OPENTIMS_SIMD_NEON
    return "neon";
#elif OPENTIMS_SIMD_TS
    return "simd";
#else
    return "plain loops";
#endif
}

constexpr std::size_t lanes()
{
#if OPENTIMS_SIMD_AVX512
    return 16;
#elif OPENTIMS_SIMD_AVX2
    return 8;
#elif OPENTIMS_SIMD_SSE2 || OPENTIMS_SIMD_NEON
    return 4;
#else
    return 1;
#endif
}

}  // anonymous namespace

extern const DecodeKernels kernels;
extern const DecodeKernels kernels = { &unshuffle, &unshuffle_pairs, &correct, &unshuffle_correct,
                                       &tof_to_mz, &tof_to_mz_f64, &scan_to_im, &scan_to_im_f64,
                                       &prefix_sum,
                                       &stream_copy32, &stream_fill32, &stream_fill64, &stream_fence,
                                       isa_name(), lanes() };

}  // namespace OPENTIMS_SIMD_NS
}  // namespace opentims_simd

#undef OPENTIMS_SIMD_TS
#undef OPENTIMS_SIMD_LITTLE_ENDIAN
#undef OPENTIMS_SIMD_X86
#undef OPENTIMS_SIMD_SSE2
#undef OPENTIMS_SIMD_SSE41
#undef OPENTIMS_SIMD_AVX2
#undef OPENTIMS_SIMD_AVX512
#undef OPENTIMS_SIMD_NEON
#undef OPENTIMS_SIMD_RESTRICT
