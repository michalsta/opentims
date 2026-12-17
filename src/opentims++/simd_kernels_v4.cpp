/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// The decode kernels at x86-64-v4 (AVX-512 F, BW, DQ, VL): 16 words per vector, and unsigned conversions to and from double.
//
// Compile as its own translation unit with `-mavx512f -mavx512bw -mavx512dq -mavx512vl -ffp-contract=off` (CMake:
// opentims_add_simd_levels). The check below is the authority, not the build
// system: without those flags this level publishes an empty table, and
// dispatch never selects it.

#include "simd_kernels.h"

#if (defined(__x86_64__) || defined(__i386__)) && defined(__AVX512F__) && defined(__AVX512BW__) && defined(__AVX512DQ__) && defined(__AVX512VL__)

#define OPENTIMS_SIMD_NS level_v4
#include "simd_kernels_impl.h"

#else

namespace opentims_simd
{
namespace level_v4
{
extern const DecodeKernels kernels;
extern const DecodeKernels kernels = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "v4 (not built)", 0 };
}  // namespace level_v4
}  // namespace opentims_simd

#endif
