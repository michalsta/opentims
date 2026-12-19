/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// The decode kernels at x86-64-v3 (AVX2, FMA): 8 words per vector.
//
// Compile as its own translation unit with `-mavx2 -mfma -ffp-contract=off` (CMake:
// opentims_add_simd_levels). The check below is the authority, not the build
// system: without those flags this level publishes an empty table, and
// dispatch never selects it.

#include "simd_kernels.h"

#if (defined(__x86_64__) || defined(__i386__)) && defined(__AVX2__) && defined(__FMA__)

#define OPENTIMS_SIMD_NS level_v3
#include "simd_kernels_impl.h"

#else

namespace opentims_simd
{
namespace level_v3
{
extern const DecodeKernels kernels;
extern const DecodeKernels kernels = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "v3 (not built)", 0 };
}  // namespace level_v3
}  // namespace opentims_simd

#endif
