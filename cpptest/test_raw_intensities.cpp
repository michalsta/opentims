/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// The raw_intensities column: detector counts as stored, beside (or instead of)
// the intensities corrected for AccumulationTime, through every decode path.

#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "opentims.h"
#include "thread_mgr.h"
#include "simd_kernels.h"
#include "tof2mz_converter.h"
#include "dataset_builder.h"

using namespace ottest;

namespace {

struct ThreadCountGuard
{
    ~ThreadCountGuard() { ThreadingManager::get_instance().set_num_threads(0); }
};

struct StreamThresholdGuard
{
    std::size_t saved = opentims_simd::stream_min_bytes();
    ~StreamThresholdGuard() { opentims_simd::set_stream_min_bytes(saved); }
};

// Frames with accumulation times other than 100 ms, so corrected and raw differ.
DatasetSpec varied_dataset(uint32_t seed)
{
    DatasetSpec spec = random_dataset(seed, 24, 30, 40);
    const double times[] = {100.0, 40.0, 50.0, 99.9, 137.5, 250.0};
    for(size_t i = 0; i < spec.frames.size(); i++)
        spec.frames[i].accumulation_time = times[i % std::size(times)];
    return spec;
}

std::vector<uint32_t> all_ids(const DatasetSpec& spec)
{
    std::vector<uint32_t> ids;
    for(const FrameSpec& f : spec.frames)
        ids.push_back(f.id);
    return ids;
}

PeakColumns columns_of(Columns& c, bool corrected = true, bool raw = true, bool others = true)
{
    PeakColumns p;
    if(others)
    {
        p.frame_ids = c.frame.data();
        p.scan_ids = c.scan.data();
        p.tofs = c.tof.data();
        p.mzs = c.mz.data();
        p.inv_ion_mobilities = c.inv_ion_mobility.data();
        p.retention_times = c.retention_time.data();
    }
    if(corrected)
        p.intensities = c.intensity.data();
    if(raw)
        p.raw_intensities = c.raw_intensity.data();
    return p;
}

// m/z = tof / 2, from a converter that is not cheap to call: extraction then
// decodes column by column (decode_by_columns) instead of in fused chunks.
class SlowMz final : public Tof2MzConverter
{
 public:
    void convert(uint32_t, double* mzs, const double* tofs, uint32_t size) override
    { for(uint32_t i = 0; i < size; i++) mzs[i] = tofs[i] / 2; }
    void convert(uint32_t, double* mzs, const uint32_t* tofs, uint32_t size) override
    { for(uint32_t i = 0; i < size; i++) mzs[i] = tofs[i] / 2.0; }
    void inverse_convert(uint32_t, uint32_t* tofs, const double* mzs, uint32_t size) override
    { for(uint32_t i = 0; i < size; i++) tofs[i] = static_cast<uint32_t>(mzs[i] * 2); }
};

class SlowMzFactory final : public Tof2MzConverterFactory
{
 public:
    std::unique_ptr<Tof2MzConverter> produce(TimsDataHandle&, pressure_compensation_strategy) override
    { return std::make_unique<SlowMz>(); }
};

class RawIntensities : public ::testing::Test
{
 protected:
    TempDir tmp;
    DatasetSpec spec;
    std::unique_ptr<TimsDataHandle> h;

    void open(DatasetSpec s, Tof2MzConverterFactory* tof_factory = nullptr)
    {
        spec = std::move(s);
        write_dataset(spec, tmp.path());
        h = std::make_unique<TimsDataHandle>(tmp.path().string(), NoPressureCompensation, tof_factory);
    }
    void TearDown() override { h.reset(); }
};

} // anonymous namespace

TEST_F(RawIntensities, BesideCorrectedAndAlone)
{
    open(varied_dataset(11));
    ThreadCountGuard guard;
    const auto ids = all_ids(spec);
    const Columns exp = expected_columns(spec, ids);
    ASSERT_NE(exp.intensity, exp.raw_intensity) << "the dataset should make them differ";
    for(size_t threads : {1, 3})
    {
        ThreadingManager::get_instance().set_num_threads(threads);
        Columns both;
        both.resize(exp.size());
        h->extract_frames(ids.data(), ids.size(), columns_of(both));
        EXPECT_EQ(both.raw_intensity, exp.raw_intensity) << threads << " threads";
        EXPECT_EQ(both.intensity, exp.intensity) << threads << " threads";
        EXPECT_EQ(both.tof, exp.tof) << threads << " threads";
        EXPECT_EQ(both.scan, exp.scan) << threads << " threads";
        EXPECT_EQ(both.frame, exp.frame) << threads << " threads";

        Columns raw_only;
        raw_only.resize(exp.size());
        h->extract_frames(ids.data(), ids.size(), columns_of(raw_only, false, true, false));
        EXPECT_EQ(raw_only.raw_intensity, exp.raw_intensity) << threads << " threads";
        EXPECT_EQ(raw_only.intensity, std::vector<uint32_t>(exp.size(), 0)) << "not requested, not written";

        Columns corrected_only;
        corrected_only.resize(exp.size());
        h->extract_frames(ids.data(), ids.size(), columns_of(corrected_only, true, false, true));
        EXPECT_EQ(corrected_only.intensity, exp.intensity) << threads << " threads";
        EXPECT_EQ(corrected_only.raw_intensity, std::vector<uint32_t>(exp.size(), 0)) << "not requested, not written";
    }
}

TEST_F(RawIntensities, RepeatedFramesAndPerFrameOutputs)
{
    open(varied_dataset(12));
    ThreadCountGuard guard;
    const std::vector<uint32_t> ids = {3, 1, 3, 7, 1, 2};
    const Columns exp = expected_columns(spec, ids);
    for(size_t threads : {1, 4})
    {
        ThreadingManager::get_instance().set_num_threads(threads);
        Columns c;
        c.resize(exp.size());
        h->extract_frames(ids.data(), ids.size(), columns_of(c, false, true, false));
        EXPECT_EQ(c.raw_intensity, exp.raw_intensity) << threads << " threads";

        // Through decode_frames(), a column per frame; the first request of frame 3
        // asks only for corrected intensities, the second only for raw ones.
        std::vector<Columns> per(ids.size());
        std::vector<TimsDataHandle::FrameOutput> outputs(ids.size());
        for(size_t i = 0; i < ids.size(); i++)
        {
            per[i].resize(h->get_frame(ids[i]).num_peaks);
            outputs[i] = columns_of(per[i], i != 2, i != 0, true);
        }
        h->decode_frames(ids.data(), ids.size(), outputs);
        for(size_t i = 0; i < ids.size(); i++)
        {
            const Columns e = expected_columns(spec, {ids[i]});
            if(i != 2)
            {
                EXPECT_EQ(per[i].intensity, e.intensity) << "request " << i;
            }
            if(i != 0)
            {
                EXPECT_EQ(per[i].raw_intensity, e.raw_intensity) << "request " << i;
            }
            EXPECT_EQ(per[i].tof, e.tof) << "request " << i;
        }
    }
}

TEST_F(RawIntensities, FrameSaveToBuffs)
{
    open(varied_dataset(13));
    std::vector<char> buffer(h->get_decomp_buffer_size());
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), &ZSTD_freeDCtx);
    for(const FrameSpec& fs : spec.frames)
    {
        const Columns exp = expected_columns(spec, {fs.id});
        const TimsFrame& f = h->get_frame(fs.id);
        for(bool own_scratch : {false, true})
        {
            Columns c;
            c.resize(exp.size());
            f.save_to_buffs(columns_of(c), own_scratch ? buffer.data() : nullptr, own_scratch ? ctx.get() : nullptr);
            EXPECT_EQ(c.raw_intensity, exp.raw_intensity) << "frame " << fs.id;
            EXPECT_EQ(c.intensity, exp.intensity) << "frame " << fs.id;
            EXPECT_EQ(c.scan, exp.scan) << "frame " << fs.id;
        }
    }
}

TEST_F(RawIntensities, StreamingStores)
{
    // Outputs written with stores that bypass the caches: forced on for this small
    // dataset (the outputs are resident, as zero-filled vectors).
    open(varied_dataset(14));
    StreamThresholdGuard stream_guard;
    ThreadCountGuard guard;
    opentims_simd::set_stream_min_bytes(0);
    const auto ids = all_ids(spec);
    const Columns exp = expected_columns(spec, ids);
    for(size_t threads : {1, 3})
    {
        ThreadingManager::get_instance().set_num_threads(threads);
        for(bool corrected : {false, true})
        {
            Columns c;
            c.resize(exp.size());
            h->extract_frames(ids.data(), ids.size(), columns_of(c, corrected, true, true));
            EXPECT_EQ(c.raw_intensity, exp.raw_intensity) << threads << " threads";
            if(corrected)
            {
                EXPECT_EQ(c.intensity, exp.intensity) << threads << " threads";
            }
            EXPECT_EQ(c.tof, exp.tof) << threads << " threads";
        }
    }
}

TEST_F(RawIntensities, ConverterNotCheapToCall)
{
    SlowMzFactory factory;
    open(varied_dataset(15), &factory);
    ThreadCountGuard guard;
    const auto ids = all_ids(spec);
    const Columns exp = expected_columns(spec, ids);
    for(size_t threads : {1, 3})
    {
        ThreadingManager::get_instance().set_num_threads(threads);
        for(bool corrected : {false, true})
        {
            Columns c;
            c.resize(exp.size());
            PeakColumns p = columns_of(c, corrected, true, false);
            p.mzs = c.mz.data();
            h->extract_frames(ids.data(), ids.size(), p);
            EXPECT_EQ(c.raw_intensity, exp.raw_intensity) << threads << " threads";
            if(corrected)
            {
                EXPECT_EQ(c.intensity, exp.intensity) << threads << " threads";
            }
            for(size_t i = 0; i < exp.size(); i++)
                ASSERT_EQ(c.mz[i], exp.tof[i] / 2.0) << "peak " << i;
        }
    }
}

TEST_F(RawIntensities, SaturatingCorrectionLeavesRawAlone)
{
    DatasetSpec s;
    FrameSpec f;
    f.id = 1;
    f.accumulation_time = 50.0; // x2
    f.scans = {{{1, 0x7FFFFFFFu}, {2, 0x80000000u}, {3, 0xFFFFFFFFu}, {4, 7}}};
    s.frames = {f};
    open(s);
    Columns c;
    c.resize(4);
    const uint32_t id = 1;
    h->extract_frames(&id, 1, columns_of(c));
    EXPECT_EQ(c.raw_intensity, (std::vector<uint32_t>{0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 7}));
    EXPECT_EQ(c.intensity, (std::vector<uint32_t>{0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFFu, 14}));
}

TEST(RawIntensitiesTestD, EqualCorrectedAt100ms)
{
    // pytest/test.d has AccumulationTime 100 ms (correction 1): raw equals corrected.
    TimsDataHandle h(test_d().string());
    std::vector<uint32_t> ids;
    for(uint32_t id = h.min_frame_id(); id <= h.max_frame_id(); id++)
        if(h.has_frame(id))
            ids.push_back(id);
    const size_t n = h.no_peaks_in_frames(ids);
    std::vector<uint32_t> raw(n), corrected(n);
    PeakColumns p;
    p.intensities = corrected.data();
    p.raw_intensities = raw.data();
    h.extract_frames(ids.data(), ids.size(), p);
    for(uint32_t id : ids)
        ASSERT_EQ(h.get_frame(id).intensity_correction, 1.0) << "frame " << id;
    EXPECT_EQ(raw, corrected);
}
