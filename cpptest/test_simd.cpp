/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// The decoder's SIMD kernels, at every level this build and CPU can run: each
// must give exactly what the scalar definition gives, and extraction must not
// depend on the level.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "opentims.h"
#include "thread_mgr.h"
#include "simd_kernels.h"
#include "dataset_builder.h"

using namespace ottest;
using namespace opentims_simd;

namespace {

std::vector<SimdLevel> available_levels()
{
    std::vector<SimdLevel> levels;
    for(int l = SIMD_LEVEL_BASELINE; l < SIMD_LEVEL_COUNT; l++)
        if(simd_level_available(static_cast<SimdLevel>(l)))
            levels.push_back(static_cast<SimdLevel>(l));
    return levels;
}

// Puts the selection back as it was.
struct LevelGuard
{
    SimdLevel saved = current_simd_level();
    ~LevelGuard() { set_simd_level(saved); }
};

uint32_t reference_correct(uint32_t v, double c)
{
    // volatile: no fused multiply-add, whatever flags this file is built with.
    volatile double product = static_cast<double>(v) * c;
    double x = product + 0.5;
    if(!(x > 0.0)) x = 0.0;
    if(!(x < 4294967295.0)) x = 4294967295.0;
    return static_cast<uint32_t>(x);
}

const size_t kLengths[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 70, 1000, 2048, 4097};

} // anonymous namespace

TEST(Simd, BaselineAlwaysAvailable)
{
    EXPECT_TRUE(simd_level_available(SIMD_LEVEL_BASELINE));
    EXPECT_TRUE(simd_level_available(current_simd_level()));
    EXPECT_FALSE(set_simd_level(SIMD_LEVEL_COUNT));
    EXPECT_EQ(simd_level_from_name("v3"), SIMD_LEVEL_V3);
    EXPECT_EQ(simd_level_from_name("avx9"), SIMD_LEVEL_COUNT);
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        EXPECT_EQ(current_simd_level(), l);
        EXPECT_GT(decode_kernels().lanes, 0u);
        std::cout << "[ level    ] " << simd_level_name(l) << ": " << decode_kernels().name
                  << ", " << decode_kernels().lanes << " lanes" << std::endl;
    }
}

TEST(Simd, UnshuffleMatchesDefinition)
{
    std::mt19937 rng(12345);
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(size_t n : kLengths)
            for(size_t offset = 0; offset < 4; offset++)   // unaligned starts
            {
                std::vector<char> planes(4 * (n + offset));
                for(char& c : planes)
                    c = static_cast<char>(rng());
                const char* b[4];
                for(int p = 0; p < 4; p++)
                    b[p] = planes.data() + p * (n + offset) + offset;
                std::vector<uint32_t> out(n + offset + 1, 0xdeadbeef);
                k.unshuffle(out.data() + offset, b[0], b[1], b[2], b[3], n);
                for(size_t i = 0; i < n; i++)
                {
                    uint32_t expected = 0;
                    for(int p = 0; p < 4; p++)
                        expected |= uint32_t(static_cast<unsigned char>(b[p][i])) << (8 * p);
                    ASSERT_EQ(out[offset + i], expected) << simd_level_name(l) << " n=" << n << " i=" << i;
                }
                ASSERT_EQ(out[offset + n], 0xdeadbeefu) << "wrote past the end";
                for(size_t i = 0; i < offset; i++)
                    ASSERT_EQ(out[i], 0xdeadbeefu) << "wrote before the start";
            }
    }
}

TEST(Simd, UnshufflePairsMatchesDefinition)
{
    std::mt19937 rng(2468);
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        for(const DecodeKernels* k : {&decode_kernels(), &baseline_kernels()})
            for(size_t n : kLengths)
                for(size_t offset = 0; offset < 4; offset++)   // pairs start at any word
                {
                    const size_t words = 2 * n + offset;
                    std::vector<char> planes(4 * words);
                    for(char& c : planes)
                        c = static_cast<char>(rng());
                    const char* b[4];
                    for(int p = 0; p < 4; p++)
                        b[p] = planes.data() + p * words + offset;
                    std::vector<uint32_t> d(n + 1, 0xdeadbeef), v(n + 1, 0xdeadbeef);
                    k->unshuffle_pairs(d.data(), v.data(), b[0], b[1], b[2], b[3], n);
                    for(size_t i = 0; i < n; i++)
                    {
                        uint32_t ed = 0, ev = 0;
                        for(int p = 0; p < 4; p++)
                        {
                            ed |= uint32_t(static_cast<unsigned char>(b[p][2 * i])) << (8 * p);
                            ev |= uint32_t(static_cast<unsigned char>(b[p][2 * i + 1])) << (8 * p);
                        }
                        ASSERT_EQ(d[i], ed) << simd_level_name(l) << " n=" << n << " i=" << i;
                        ASSERT_EQ(v[i], ev) << simd_level_name(l) << " n=" << n << " i=" << i;
                    }
                    ASSERT_EQ(d[n], 0xdeadbeefu) << "wrote past the end";
                    ASSERT_EQ(v[n], 0xdeadbeefu) << "wrote past the end";
                }
    }
}

TEST(Simd, CorrectionMatchesDefinition)
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const double factors[] = {1.0, 100.0 / 100.008, 100.0 / 99.9, 0.5, 2.0, 1e-3, 3.7, 1e10,
                              0.0, -1.0, -0.0, nan, inf, -inf, 4294967295.0, 1.0 / 4294967295.0};
    const uint32_t edges[] = {0u, 1u, 2u, 3u, 0x7fffffffu, 0x80000000u, 0x80000001u, 0xfffffffeu, 0xffffffffu};
    std::mt19937 rng(54321);
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(double c : factors)
            for(size_t n : kLengths)
            {
                std::vector<uint32_t> v(n + 1);
                for(size_t i = 0; i < n; i++)
                    v[i] = (i % 3 == 0) ? edges[(i / 3) % std::size(edges)] : static_cast<uint32_t>(rng() >> (rng() % 32));
                v[n] = 0xdeadbeef;
                const std::vector<uint32_t> in = v;
                k.correct_intensities(v.data(), n, c);
                for(size_t i = 0; i < n; i++)
                    ASSERT_EQ(v[i], reference_correct(in[i], c))
                        << simd_level_name(l) << " c=" << c << " v=" << in[i] << " n=" << n << " i=" << i;
                ASSERT_EQ(v[n], 0xdeadbeefu) << "wrote past the end";
            }
    }
}

TEST(Simd, UnshuffleCorrectMatchesTheTwoKernels)
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const double factors[] = {1.0, 100.0 / 100.008, 100.0 / 99.9, 0.5, 2.0, 3.7, 1e10,
                              0.0, -1.0, nan, inf, -inf, 4294967295.0 / 1e6};
    std::mt19937 rng(13579);
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(double c : factors)
            for(size_t n : kLengths)
                for(size_t offset = 0; offset < 4; offset += 3)
                {
                    const size_t words = 2 * n + offset;
                    std::vector<char> planes(4 * words);
                    for(char& ch : planes)
                        ch = static_cast<char>(rng());
                    char* b[4];
                    for(int p = 0; p < 4; p++)
                        b[p] = planes.data() + p * words + offset;
                    // Real-sized intensities mostly (top planes zero), some of any size.
                    for(size_t i = 0; i < n; i++)
                        if(rng() % 4 != 0)
                            b[3][2 * i + 1] = b[2][2 * i + 1] = 0;
                    std::vector<uint32_t> d(n + 1, 0xdeadbeef), v(n + 1, 0xdeadbeef);
                    std::vector<uint32_t> ed(n + 1, 0xdeadbeef), ev(n + 1, 0xdeadbeef);
                    k.unshuffle_correct(d.data(), v.data(), b[0], b[1], b[2], b[3], n, c);
                    baseline_kernels().unshuffle_pairs(ed.data(), ev.data(), b[0], b[1], b[2], b[3], n);
                    for(size_t i = 0; i < n; i++)
                        ev[i] = reference_correct(ev[i], c);
                    ASSERT_EQ(d, ed) << simd_level_name(l) << " c=" << c << " n=" << n;
                    ASSERT_EQ(v, ev) << simd_level_name(l) << " c=" << c << " n=" << n;
                }
    }
}

TEST(Simd, CorrectionDecidesClampingFromTheValues)
{
    // Factors above 1 with real-sized values: the clamps cannot act, so the
    // levels that look at the largest value take the vector path. With one
    // value near UINT32_MAX in the batch they must clamp.
    const double factors[] = {2.0, 3.7, 100.0 / 99.9, 1000.0, 1.0 + 1e-12, 4294967295.0 / 1e6};
    std::mt19937 rng(97531);
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(double c : factors)
            for(size_t n : kLengths)
                for(int big : {0, 1})
                {
                    std::vector<uint32_t> v(n + 1);
                    for(size_t i = 0; i < n; i++)
                        v[i] = 1 + rng() % 1000000;
                    if(big && n > 0)
                        v[rng() % n] = 0xffffffffu - (rng() % 3);
                    v[n] = 0xdeadbeef;
                    const std::vector<uint32_t> in = v;
                    k.correct_intensities(v.data(), n, c);
                    for(size_t i = 0; i < n; i++)
                        ASSERT_EQ(v[i], reference_correct(in[i], c))
                            << simd_level_name(l) << " c=" << c << " v=" << in[i] << " n=" << n << " i=" << i;
                    ASSERT_EQ(v[n], 0xdeadbeefu) << "wrote past the end";
                }
    }
}

TEST(Simd, TofToMzMatchesDefinition)
{
    std::mt19937 rng(8642);
    const double params[][2] = {{9.123456789, 1.234567e-4}, {0.0, 1.0}, {-3.5, 2.5e-5}, {1e3, -1e-3}};
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(const auto& p : params)
            for(size_t n : kLengths)
                for(size_t offset = 0; offset < 3; offset++)
                {
                    std::vector<uint32_t> t(n + offset);
                    for(size_t i = 0; i < t.size(); i++)
                        t[i] = (i % 7 == 0) ? (i % 2 ? 0xffffffffu : 0u) : static_cast<uint32_t>(rng() >> (rng() % 32));
                    std::vector<double> mz(n + offset + 1, -1.0);
                    k.tof_to_mz(mz.data() + offset, t.data() + offset, n, p[0], p[1]);
                    for(size_t i = 0; i < n; i++)
                    {
                        volatile double product = p[1] * static_cast<double>(t[offset + i]);
                        const double x = p[0] + product;
                        const double expected = x * x;
                        ASSERT_EQ(std::memcmp(&mz[offset + i], &expected, sizeof(double)), 0)
                            << simd_level_name(l) << " tof=" << t[offset + i] << " n=" << n << " i=" << i
                            << " got " << mz[offset + i] << " expected " << expected;
                    }
                    ASSERT_EQ(mz[offset + n], -1.0) << "wrote past the end";
                    for(size_t i = 0; i < offset; i++)
                        ASSERT_EQ(mz[i], -1.0) << "wrote before the start";
                }
    }
}

// The other open-source converter kernels: (a + b * x)^2 from doubles, and
// a + b * x from uint32 and doubles, bit for bit against the unfused definition.
TEST(Simd, ConverterKernelsMatchDefinition)
{
    std::mt19937 rng(9753);
    const double params[][2] = {{9.123456789, 1.234567e-4}, {0.0, 1.0}, {-3.5, 2.5e-5}, {1.6, -1.1e-3}};
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(const auto& p : params)
            for(size_t n : kLengths)
                for(size_t offset = 0; offset < 3; offset++)
                {
                    std::vector<uint32_t> u(n + offset);
                    std::vector<double> d(n + offset);
                    for(size_t i = 0; i < u.size(); i++)
                    {
                        u[i] = (i % 7 == 0) ? (i % 2 ? 0xffffffffu : 0u) : static_cast<uint32_t>(rng() >> (rng() % 32));
                        d[i] = (i % 5 == 0) ? static_cast<double>(u[i]) : std::ldexp(static_cast<double>(rng()), -static_cast<int>(rng() % 40));
                    }
                    for(int which = 0; which < 3; which++)
                    {
                        std::vector<double> out(n + offset + 1, -1.0);
                        if(which == 0) k.tof_to_mz_f64(out.data() + offset, d.data() + offset, n, p[0], p[1]);
                        if(which == 1) k.scan_to_im(out.data() + offset, u.data() + offset, n, p[0], p[1]);
                        if(which == 2) k.scan_to_im_f64(out.data() + offset, d.data() + offset, n, p[0], p[1]);
                        for(size_t i = 0; i < n; i++)
                        {
                            const double x = which == 1 ? static_cast<double>(u[offset + i]) : d[offset + i];
                            volatile double product = p[1] * x;
                            const double y = p[0] + product;
                            const double expected = which == 0 ? y * y : y;
                            ASSERT_EQ(std::memcmp(&out[offset + i], &expected, sizeof(double)), 0)
                                << simd_level_name(l) << " kernel " << which << " x=" << x << " n=" << n << " i=" << i
                                << " got " << out[offset + i] << " expected " << expected;
                        }
                        ASSERT_EQ(out[offset + n], -1.0) << "wrote past the end";
                        for(size_t i = 0; i < offset; i++)
                            ASSERT_EQ(out[i], -1.0) << "wrote before the start";
                    }
                }
    }
}

TEST(Simd, PrefixSumMatchesDefinition)
{
    std::mt19937 rng(1357);
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(size_t n : kLengths)
            for(uint32_t start : {0u, 7u, 0xffffffffu, 0x80000000u})
                for(size_t offset = 0; offset < 3; offset++)
                {
                    std::vector<uint32_t> v(n + offset + 1, 0xdeadbeef);
                    for(size_t i = 0; i < n; i++)
                        v[offset + i] = (i % 5 == 0) ? 0xfffffff0u + uint32_t(rng() % 16) : uint32_t(rng() % 1000);
                    std::vector<uint32_t> expected(v);
                    uint32_t acc = start;
                    for(size_t i = 0; i < n; i++)
                    {
                        acc += expected[offset + i];
                        expected[offset + i] = acc;
                    }
                    const uint32_t last = k.prefix_sum(v.data() + offset, n, start);
                    ASSERT_EQ(last, acc) << simd_level_name(l) << " n=" << n << " start=" << start;
                    ASSERT_EQ(v, expected) << simd_level_name(l) << " n=" << n << " start=" << start;
                }
    }
}

namespace {

// Scans of every size around the decoder's 2048-word (1024-peak) chunks.
DatasetSpec chunky_dataset()
{
    DatasetSpec spec;
    std::mt19937 rng(777);
    const size_t scan_sizes[] = {0, 1, 3, 0, 1023, 1, 1024, 1025, 0, 2047, 2, 5000, 0, 0, 17, 1024, 1, 0};
    for(uint32_t f = 1; f <= 3; f++)
    {
        FrameSpec frame;
        frame.id = f;
        frame.time = f;
        frame.accumulation_time = f == 1 ? 100.0 : (f == 2 ? 100.008 : 37.3);
        for(size_t sz : scan_sizes)
        {
            std::vector<Peak> scan;
            uint32_t tof = rng() % 100;
            for(size_t i = 0; i < sz; i++)
            {
                tof += 1 + rng() % 300;
                scan.push_back({tof, static_cast<uint32_t>(1 + rng() % 100000)});
            }
            frame.scans.push_back(scan);
        }
        if(f == 3)
            frame.scans.resize(frame.scans.size() - 1);   // a frame ending in a non-empty scan
        spec.frames.push_back(frame);
    }
    return spec;
}

Columns extract(TimsDataHandle& h, const std::vector<uint32_t>& ids)
{
    Columns c;
    c.resize(h.no_peaks_in_frames(ids));
    h.extract_frames(ids, c.frame.data(), c.scan.data(), c.tof.data(), c.intensity.data(),
                     nullptr, nullptr, nullptr);
    return c;
}

} // anonymous namespace

TEST(Simd, ExtractionSameAtEveryLevel)
{
    const DatasetSpec spec = chunky_dataset();
    TempDir dir;
    write_dataset(spec, dir / "chunky.d");
    TimsDataHandle h((dir / "chunky.d").string());
    std::vector<uint32_t> ids = {1, 2, 3};

    Columns expected;
    for(const FrameSpec& f : spec.frames)
        for(uint32_t s = 0; s < f.num_scans(); s++)
            for(const Peak& p : f.scans[s])
            {
                expected.frame.push_back(f.id);
                expected.scan.push_back(s);
                expected.tof.push_back(p.tof);
                expected.intensity.push_back(corrected_intensity(p.intensity, f.accumulation_time));
            }

    TimsDataHandle golden(OPENTIMS_TEST_D);
    std::vector<uint32_t> golden_ids = {1, 2};
    LevelGuard guard;
    ASSERT_TRUE(set_simd_level(SIMD_LEVEL_BASELINE));
    const Columns golden_baseline = extract(golden, golden_ids);

    for(SimdLevel l : available_levels())
    {
        ASSERT_TRUE(set_simd_level(l));
        const Columns c = extract(h, ids);
        EXPECT_EQ(c.frame, expected.frame) << simd_level_name(l);
        EXPECT_EQ(c.scan, expected.scan) << simd_level_name(l);
        EXPECT_EQ(c.tof, expected.tof) << simd_level_name(l);
        EXPECT_EQ(c.intensity, expected.intensity) << simd_level_name(l);

        const Columns g = extract(golden, golden_ids);
        EXPECT_EQ(g.tof, golden_baseline.tof) << simd_level_name(l);
        EXPECT_EQ(g.intensity, golden_baseline.intensity) << simd_level_name(l);
        EXPECT_EQ(g.scan, golden_baseline.scan) << simd_level_name(l);
    }
}

TEST(Simd, FusedAndStreamedExtractionMatchExpected)
{
    // Every column subset, with and without streaming stores, at every level,
    // single- and multi-threaded, with a repeated frame; output offsets of odd
    // peak counts exercise the streaming kernels' unaligned heads and tails.
    struct Restore
    {
        size_t threshold = stream_min_bytes();
        ~Restore()
        {
            set_stream_min_bytes(threshold);
            ThreadingManager::get_instance().set_num_threads(0);
        }
    } restore;
    const DatasetSpec spec = chunky_dataset();
    TempDir dir;
    write_dataset(spec, dir / "chunky.d");
    TimsDataHandle h((dir / "chunky.d").string());
    const std::vector<uint32_t> ids = {1, 2, 3, 2};
    const Columns exp = expected_columns(spec, ids);
    const size_t n = exp.size();

    LevelGuard guard;
    for(SimdLevel l : available_levels())
        for(size_t threshold : {size_t(0), std::numeric_limits<size_t>::max()})
            for(size_t threads : {1, 3})
                for(unsigned mask : {0x7Fu, 0x01u, 0x02u, 0x0Cu, 0x10u, 0x20u, 0x40u, 0x30u})
                {
                    ASSERT_TRUE(set_simd_level(l));
                    set_stream_min_bytes(threshold);
                    ThreadingManager::get_instance().set_num_threads(threads);
                    Columns got;
                    got.resize(n);
                    auto col = [&](auto& v, unsigned bit) { return (mask & bit) ? v.data() : nullptr; };
                    h.extract_frames(ids.data(), ids.size(),
                                     col(got.frame, 0x01), col(got.scan, 0x02), col(got.tof, 0x04), col(got.intensity, 0x08),
                                     col(got.mz, 0x10), col(got.inv_ion_mobility, 0x20), col(got.retention_time, 0x40));
                    const std::string what = std::string(simd_level_name(l)) + (threshold == 0 ? " streamed" : "")
                                           + ", " + std::to_string(threads) + " threads, columns " + std::to_string(mask);
                    if(mask & 0x01) { EXPECT_EQ(got.frame, exp.frame) << what; }
                    if(mask & 0x02) { EXPECT_EQ(got.scan, exp.scan) << what; }
                    if(mask & 0x04) { EXPECT_EQ(got.tof, exp.tof) << what; }
                    if(mask & 0x08) { EXPECT_EQ(got.intensity, exp.intensity) << what; }
                    if(mask & 0x10) { EXPECT_EQ(got.mz, exp.mz) << what; }
                    if(mask & 0x20) { EXPECT_EQ(got.inv_ion_mobility, exp.inv_ion_mobility) << what; }
                    if(mask & 0x40) { EXPECT_EQ(got.retention_time, exp.retention_time) << what; }
                }
}

TEST(Simd, StreamingKernelsMatchPlainCopies)
{
    for(SimdLevel l : available_levels())
    {
        LevelGuard guard;
        ASSERT_TRUE(set_simd_level(l));
        const DecodeKernels& k = decode_kernels();
        for(size_t n : {size_t(0), size_t(1), size_t(7), size_t(16), size_t(17), size_t(100), size_t(1031)})
            for(size_t offset = 0; offset < 16; offset++)
            {
                std::vector<uint32_t> src(n), dst(n + offset + 1, 0xdeadbeef);
                for(size_t i = 0; i < n; i++)
                    src[i] = uint32_t(i * 2654435761u);
                k.stream_copy32(dst.data() + offset, src.data(), n);
                std::vector<uint32_t> f32(n + offset + 1, 0xdeadbeef);
                k.stream_fill32(f32.data() + offset, 0x12345678u, n);
                std::vector<double> f64(n + offset + 1, -1.0);
                k.stream_fill64(f64.data() + offset, 3.25, n);
                k.stream_fence();
                for(size_t i = 0; i < offset; i++)
                {
                    ASSERT_EQ(dst[i], 0xdeadbeefu);
                    ASSERT_EQ(f32[i], 0xdeadbeefu);
                    ASSERT_EQ(f64[i], -1.0);
                }
                for(size_t i = 0; i < n; i++)
                {
                    ASSERT_EQ(dst[offset + i], src[i]) << simd_level_name(l) << " n=" << n << " offset=" << offset;
                    ASSERT_EQ(f32[offset + i], 0x12345678u);
                    ASSERT_EQ(f64[offset + i], 3.25);
                }
                ASSERT_EQ(dst[offset + n], 0xdeadbeefu) << "wrote past the end";
                ASSERT_EQ(f32[offset + n], 0xdeadbeefu) << "wrote past the end";
                ASSERT_EQ(f64[offset + n], -1.0) << "wrote past the end";
            }
    }
}
