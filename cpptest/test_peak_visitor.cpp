/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// TimsFrame::for_each_peak, TimsDataHandle::for_each_frame and
// TimsDataHandle::sum_intensity_in_tof_ranges, against extraction and brute force.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "opentims.h"
#include "thread_mgr.h"
#include "dataset_builder.h"

using namespace ottest;

namespace {

struct ThreadCountGuard
{
    ~ThreadCountGuard() { ThreadingManager::get_instance().set_num_threads(0); }
};

std::vector<uint32_t> all_ids(const DatasetSpec& spec)
{
    std::vector<uint32_t> ids;
    for(const FrameSpec& f : spec.frames)
        ids.push_back(f.id);
    return ids;
}

// A random dataset whose frames do not all have an intensity correction of 1.
DatasetSpec corrected_dataset(uint32_t seed)
{
    DatasetSpec spec = random_dataset(seed, 24, 30, 12);
    const double accumulation_times[] = {100.0, 99.953, 100.008, 37.5, 250.0};
    for(size_t i = 0; i < spec.frames.size(); i++)
        spec.frames[i].accumulation_time = accumulation_times[i % 5];
    return spec;
}

uint32_t max_num_scans(const DatasetSpec& spec)
{
    uint32_t n = 0;
    for(const FrameSpec& f : spec.frames)
        n = (std::max)(n, f.num_scans());
    return n;
}

struct Visited
{
    std::vector<uint32_t> scan, tof, intensity;
};

Visited visit_all(const TimsFrame& frame, char* buffer = nullptr, ZSTD_DCtx* ctx = nullptr)
{
    Visited v;
    frame.for_each_peak([&](uint32_t scan, uint32_t tof, uint32_t intensity)
    {
        v.scan.push_back(scan);
        v.tof.push_back(tof);
        v.intensity.push_back(intensity);
    }, buffer, ctx);
    return v;
}

} // anonymous namespace

TEST(ForEachPeak, VisitsWhatExtractionReturns)
{
    const DatasetSpec spec = corrected_dataset(11);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());

    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), &ZSTD_freeDCtx);
    std::vector<char> buffer(h.get_decomp_buffer_size());
    for(const FrameSpec& f : spec.frames)
    {
        const Columns exp = expected_columns(spec, {f.id});
        const TimsFrame& frame = h.get_frame(f.id);
        for(const Visited& got : {visit_all(frame), visit_all(frame, buffer.data(), ctx.get())})
        {
            EXPECT_EQ(got.scan, exp.scan) << "frame " << f.id;
            EXPECT_EQ(got.tof, exp.tof) << "frame " << f.id;
            EXPECT_EQ(got.intensity, exp.intensity) << "frame " << f.id;
        }
    }
}

TEST(ForEachPeak, MatchesSaveToBuffsOnTheRealDataset)
{
    TimsDataHandle h(test_d().string());
    for(const auto& [id, frame] : h.get_frame_descs())
    {
        std::vector<uint32_t> scan(frame.num_peaks), tof(frame.num_peaks), intensity(frame.num_peaks);
        frame.save_to_buffs(nullptr, scan.data(), tof.data(), intensity.data(), nullptr, nullptr, nullptr,
                            nullptr, nullptr);
        const Visited got = visit_all(frame);
        EXPECT_EQ(got.scan, scan) << "frame " << id;
        EXPECT_EQ(got.tof, tof) << "frame " << id;
        EXPECT_EQ(got.intensity, intensity) << "frame " << id;
    }
}

TEST(ForEachPeak, RejectsScanHeadersClaimingTooManyPeaks)
{
    DatasetSpec spec;
    FrameSpec f;
    f.scans = {{{10, 5}, {20, 6}}, {{30, 7}}, {{40, 8}}};
    std::vector<uint32_t> w = frame_words(f);
    w[1] = 2 * 1000; // scan 0 claims 1000 peaks
    f.words = w;
    spec.frames.push_back(f);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());
    try
    {
        visit_all(h.get_frame(1));
        FAIL() << "no exception";
    }
    catch(const std::runtime_error& e)
    {
        EXPECT_NE(std::string(e.what()).find("more peaks than NumPeaks"), std::string::npos) << e.what();
    }
}

TEST(ForEachFrame, VisitsEveryRequestOnceWithItsFrame)
{
    ThreadCountGuard guard;
    const DatasetSpec spec = corrected_dataset(12);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());

    std::vector<uint32_t> ids = all_ids(spec);
    ids.push_back(ids[3]);                    // repeats are allowed
    std::reverse(ids.begin(), ids.end());     // and any order
    for(size_t n_threads : {1, 2, 8})
    {
        ThreadingManager::get_instance().set_num_threads(n_threads);
        std::vector<std::atomic<int>> seen(ids.size());
        std::atomic<bool> wrong_frame(false);
        h.for_each_frame(ids.data(), ids.size(),
            [&](size_t k, size_t, const TimsFrame& frame, char* buffer, ZSTD_DCtx* ctx)
            {
                seen[k]++;
                if(frame.id != ids[k] || buffer == nullptr || ctx == nullptr)
                    wrong_frame = true;
            });
        EXPECT_FALSE(wrong_frame) << n_threads << " threads";
        for(size_t k = 0; k < ids.size(); k++)
            EXPECT_EQ(seen[k], 1) << "request " << k << ", " << n_threads << " threads";
    }
}

TEST(ForEachFrame, WorkersAreNumberedAndCountedFirst)
{
    // Per-worker scratch memory sized by before_visiting and indexed by worker is
    // never shared between threads.
    ThreadCountGuard guard;
    const DatasetSpec spec = corrected_dataset(14);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());
    std::vector<uint32_t> ids = all_ids(spec);
    for(int rep = 0; rep < 3; rep++)
    {
        const std::vector<uint32_t> copy(ids);   // inserting a vector's own range into it is undefined
        ids.insert(ids.end(), copy.begin(), copy.end());
    }
    for(size_t n_threads : {1, 2, 8})
    {
        ThreadingManager::get_instance().set_num_threads(n_threads);
        size_t before_calls = 0, n_workers = 0;
        std::unique_ptr<std::atomic<int>[]> busy;
        std::atomic<bool> bad(false), shared(false);
        h.for_each_frame(ids.data(), ids.size(),
            [&](size_t, size_t worker, const TimsFrame&, char*, ZSTD_DCtx*)
            {
                if(before_calls != 1 || worker >= n_workers)
                {
                    bad = true;
                    return;
                }
                if(busy[worker]++ != 0)
                    shared = true;
                std::this_thread::yield();
                busy[worker]--;
            },
            [&](size_t n)
            {
                before_calls++;
                n_workers = n;
                busy.reset(new std::atomic<int>[n]());
            });
        EXPECT_EQ(before_calls, 1u) << n_threads << " threads";
        EXPECT_GE(n_workers, 1u);
        EXPECT_LE(n_workers, ThreadingManager::get_instance().get_no_opentims_threads_planned());   // n_threads, times I/O overhead
        EXPECT_FALSE(bad) << n_threads << " threads";
        EXPECT_FALSE(shared) << n_threads << " threads";
    }
    // No frames: still counted, never visited.
    size_t counted = 0;
    h.for_each_frame(ids.data(), 0, [](size_t, size_t, const TimsFrame&, char*, ZSTD_DCtx*) { FAIL(); },
                     [&](size_t n) { counted = n; });
    EXPECT_EQ(counted, 1u);
}

TEST(ForEachFrame, RethrowsTheVisitorsException)
{
    ThreadCountGuard guard;
    const DatasetSpec spec = corrected_dataset(13);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());
    const std::vector<uint32_t> ids = all_ids(spec);
    for(size_t n_threads : {1, 4})
    {
        ThreadingManager::get_instance().set_num_threads(n_threads);
        try
        {
            h.for_each_frame(ids.data(), ids.size(), [](size_t k, size_t, const TimsFrame&, char*, ZSTD_DCtx*)
            {
                if(k == 7)
                    throw std::runtime_error("visitor failed on request 7");
            });
            FAIL() << "no exception, " << n_threads << " threads";
        }
        catch(const std::runtime_error& e)
        {
            EXPECT_STREQ(e.what(), "visitor failed on request 7");
        }
    }
}

TEST(SumIntensityInTofRanges, MatchesBruteForce)
{
    ThreadCountGuard guard;
    const DatasetSpec spec = corrected_dataset(14);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());

    std::vector<uint32_t> ids = all_ids(spec);
    ids.push_back(ids[0]);
    const size_t n_scans = max_num_scans(spec) + 3; // more columns than scans is fine
    const size_t n_regions = 4;

    // Random per-scan ranges; region 2 is empty on every other scan (start >= stop),
    // region 3 covers everything and overlaps the others.
    std::mt19937 rng(14);
    std::uniform_int_distribution<int64_t> tof(-5, int64_t(kTofMax) + 5);
    std::vector<int64_t> start(n_regions * n_scans), stop(n_regions * n_scans);
    const Columns everything = expected_columns(spec, ids);
    for(size_t r = 0; r < n_regions; r++)
        for(size_t s = 0; s < n_scans; s++)
        {
            int64_t a = tof(rng), b = tof(rng);
            if(a > b) std::swap(a, b);
            if(r == 2 && s % 2) std::swap(a, b);
            if(r == 3) { a = std::numeric_limits<int64_t>::min(); b = std::numeric_limits<int64_t>::max(); }
            start[r * n_scans + s] = a;
            stop[r * n_scans + s] = b;
        }
    // Region 0 starts and stops exactly on TOFs that occur in each scan, so that the
    // half-open edges [start, stop) are exercised.
    for(size_t s = 0; s < n_scans; s++)
    {
        std::vector<uint32_t> tofs;
        for(size_t i = 0; i < everything.size(); i++)
            if(everything.scan[i] == s)
                tofs.push_back(everything.tof[i]);
        if(tofs.size() < 2)
            continue;
        std::sort(tofs.begin(), tofs.end());
        start[s] = tofs[tofs.size() / 3];
        stop[s] = tofs[2 * tofs.size() / 3];
    }

    // Thresholds equal to intensities that occur, so that ">=" is told apart from ">".
    std::vector<uint32_t> sorted = everything.intensity;
    std::sort(sorted.begin(), sorted.end());
    ASSERT_FALSE(sorted.empty());
    const std::vector<uint64_t> thresholds = {0, 1, sorted.front(), sorted[sorted.size() / 2], sorted.back(),
                                              uint64_t(sorted.back()) + 1, uint64_t(1) << 40};
    for(uint64_t threshold : thresholds)
    {
        std::vector<uint64_t> exp(ids.size() * n_regions * 2, 0);
        for(size_t k = 0; k < ids.size(); k++)
        {
            const Columns c = expected_columns(spec, {ids[k]});
            for(size_t i = 0; i < c.size(); i++)
                for(size_t r = 0; r < n_regions; r++)
                {
                    const size_t at = r * n_scans + c.scan[i];
                    if(int64_t(c.tof[i]) < start[at] || int64_t(c.tof[i]) >= stop[at])
                        continue;
                    exp[(k * n_regions + r) * 2 + 1] += c.intensity[i];
                    if(c.intensity[i] >= threshold)
                        exp[(k * n_regions + r) * 2] += c.intensity[i];
                }
        }
        for(size_t n_threads : {1, 4})
        {
            ThreadingManager::get_instance().set_num_threads(n_threads);
            std::vector<uint64_t> got(exp.size(), 12345);
            h.sum_intensity_in_tof_ranges(ids.data(), ids.size(), start.data(), stop.data(),
                                          n_regions, n_scans, threshold, got.data());
            EXPECT_EQ(got, exp) << "threshold " << threshold << ", " << n_threads << " threads";
        }
    }
}

TEST(SumIntensityInTofRanges, RejectsRangesCoveringTooFewScans)
{
    const DatasetSpec spec = corrected_dataset(15);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());
    const std::vector<uint32_t> ids = all_ids(spec);
    const size_t n_scans = max_num_scans(spec) - 1;
    std::vector<int64_t> start(n_scans, 0), stop(n_scans, 1);
    std::vector<uint64_t> out(ids.size() * 2);
    EXPECT_THROW(h.sum_intensity_in_tof_ranges(ids.data(), ids.size(), start.data(), stop.data(),
                                               1, n_scans, 0, out.data()),
                 std::invalid_argument);
}

TEST(SumIntensityInTofRanges, UnknownFrameAndEmptyRequests)
{
    const DatasetSpec spec = corrected_dataset(16);
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());
    const size_t n_scans = max_num_scans(spec);
    std::vector<int64_t> start(n_scans, 0), stop(n_scans, std::numeric_limits<int64_t>::max());
    std::vector<uint64_t> out(2, 99);

    const uint32_t missing = 100000;
    EXPECT_THROW(h.sum_intensity_in_tof_ranges(&missing, 1, start.data(), stop.data(), 1, n_scans, 0, out.data()),
                 std::out_of_range);

    h.sum_intensity_in_tof_ranges(nullptr, 0, start.data(), stop.data(), 1, n_scans, 0, out.data());
    EXPECT_EQ(out, (std::vector<uint64_t>{99, 99})); // nothing to write

    const uint32_t first = spec.frames[0].id;
    h.sum_intensity_in_tof_ranges(&first, 1, nullptr, nullptr, 0, n_scans, 0, out.data());
    EXPECT_EQ(out, (std::vector<uint64_t>{99, 99})); // no regions: nothing to write either
}

TEST(SumIntensityInTofRanges, ScansWithUnsortedOrRepeatedTofs)
{
    // Sums use binary search where a scan's TOFs increase; scans whose TOFs go
    // down (deltas wrapping around, as corrupt data could have) or repeat must
    // still give the brute-force sums.
    ThreadCountGuard guard;
    DatasetSpec spec;
    std::mt19937 rng(77);
    std::uniform_int_distribution<uint32_t> tof(0, 1000), intensity(1, 100);
    for(uint32_t id = 1; id <= 3; id++)
    {
        FrameSpec f;
        f.id = id;
        f.time = id;
        f.accumulation_time = id == 2 ? 37.5 : 100.0;
        for(uint32_t s = 0; s < 9; s++)
        {
            std::vector<Peak> scan;
            for(int i = 0; i < 200; i++)   // long enough for binary search
                scan.push_back({tof(rng), intensity(rng)});
            if(s % 3 == 1)
                std::sort(scan.begin(), scan.end(), [](const Peak& a, const Peak& b) { return a.tof < b.tof; });
            if(s % 3 == 2)
            {
                std::sort(scan.begin(), scan.end(), [](const Peak& a, const Peak& b) { return a.tof < b.tof; });
                for(size_t i = 1; i < scan.size(); i += 2)
                    scan[i].tof = scan[i - 1].tof;   // sorted, with repeats
            }
            f.scans.push_back(scan);
        }
        spec.frames.push_back(f);
    }
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());

    const std::vector<uint32_t> ids = all_ids(spec);
    const size_t n_scans = 9, n_regions = 40;  // enough for binary search on long scans
    std::vector<int64_t> start(n_regions * n_scans), stop(n_regions * n_scans);
    std::uniform_int_distribution<int64_t> bound(-10, 1010);
    for(size_t i = 0; i < start.size(); i++)
    {
        start[i] = bound(rng);
        stop[i] = bound(rng);
        if(i % 4 != 0 && start[i] > stop[i])
            std::swap(start[i], stop[i]);
    }
    for(uint64_t threshold : {uint64_t(0), uint64_t(50)})
    {
        std::vector<uint64_t> exp(ids.size() * n_regions * 2, 0);
        for(size_t k = 0; k < ids.size(); k++)
        {
            const Columns c = expected_columns(spec, {ids[k]});
            for(size_t i = 0; i < c.size(); i++)
                for(size_t r = 0; r < n_regions; r++)
                {
                    const size_t at = r * n_scans + c.scan[i];
                    if(int64_t(c.tof[i]) < start[at] || int64_t(c.tof[i]) >= stop[at])
                        continue;
                    exp[(k * n_regions + r) * 2 + 1] += c.intensity[i];
                    if(c.intensity[i] >= threshold)
                        exp[(k * n_regions + r) * 2] += c.intensity[i];
                }
        }
        std::vector<uint64_t> got(exp.size(), 12345);
        h.sum_intensity_in_tof_ranges(ids.data(), ids.size(), start.data(), stop.data(),
                                      n_regions, n_scans, threshold, got.data());
        EXPECT_EQ(got, exp) << "threshold " << threshold;
    }
}

TEST(SumIntensityInTofRanges, ScansAcrossDecodingChunks)
{
    // Frames decoded in chunks of thousands of peaks: scans that straddle chunk
    // boundaries, scans longer than the window (which must grow), empty scans
    // and an unsorted long scan; few regions (summed peak by peak) and many
    // (binary search), wide (running sums) and narrow (peaks summed directly),
    // against brute force.
    ThreadCountGuard guard;
    DatasetSpec spec;
    std::mt19937 rng(4242);
    std::uniform_int_distribution<uint32_t> intensity(1, 1000);
    const std::vector<std::vector<uint32_t>> scan_sizes = {
        {3000, 5000, 0, 9000, 1, 4100, 0, 17000, 2},
        {4096, 4096, 4095, 1, 4097, 0, 8192},
        {20000}};
    for(uint32_t id = 1; id <= scan_sizes.size(); id++)
    {
        FrameSpec f;
        f.id = id;
        f.time = id;
        f.accumulation_time = id == 2 ? 99.953 : 100.0;
        for(size_t s = 0; s < scan_sizes[id - 1].size(); s++)
        {
            const uint32_t size = scan_sizes[id - 1][s];
            std::uniform_int_distribution<uint32_t> tof(0, 4 * size + 10);
            std::vector<Peak> scan;
            for(uint32_t i = 0; i < size; i++)
                scan.push_back({tof(rng), intensity(rng)});
            if(!(id == 1 && s == 3))   // frame 1, scan 3 stays unsorted
                std::sort(scan.begin(), scan.end(), [](const Peak& a, const Peak& b) { return a.tof < b.tof; });
            f.scans.push_back(scan);
        }
        spec.frames.push_back(f);
    }
    TempDir tmp;
    write_dataset(spec, tmp.path());
    TimsDataHandle h(tmp.path().string());

    std::vector<uint32_t> ids = all_ids(spec);
    ids.push_back(1);
    const size_t n_scans = 9;
    for(const auto [n_regions, narrow] : {std::pair<size_t, bool>{2, false}, {50, false}, {50, true}})
    {
        std::vector<int64_t> start(n_regions * n_scans), stop(n_regions * n_scans);
        std::uniform_int_distribution<int64_t> bound(-10, 80000), width(0, 40);
        for(size_t i = 0; i < start.size(); i++)
        {
            start[i] = bound(rng);
            stop[i] = narrow ? start[i] + width(rng) : bound(rng);
            if(i % 5 != 0 && start[i] > stop[i])
                std::swap(start[i], stop[i]);
        }
        const uint64_t threshold = 300;
        std::vector<uint64_t> exp(ids.size() * n_regions * 2, 0);
        for(size_t k = 0; k < ids.size(); k++)
        {
            const Columns c = expected_columns(spec, {ids[k]});
            for(size_t i = 0; i < c.size(); i++)
                for(size_t r = 0; r < n_regions; r++)
                {
                    const size_t at = r * n_scans + c.scan[i];
                    if(int64_t(c.tof[i]) < start[at] || int64_t(c.tof[i]) >= stop[at])
                        continue;
                    exp[(k * n_regions + r) * 2 + 1] += c.intensity[i];
                    if(c.intensity[i] >= threshold)
                        exp[(k * n_regions + r) * 2] += c.intensity[i];
                }
        }
        for(size_t n_threads : {1, 3})
        {
            ThreadingManager::get_instance().set_num_threads(n_threads);
            std::vector<uint64_t> got(exp.size(), 12345);
            h.sum_intensity_in_tof_ranges(ids.data(), ids.size(), start.data(), stop.data(),
                                          n_regions, n_scans, threshold, got.data());
            EXPECT_EQ(got, exp) << n_regions << (narrow ? " narrow" : " wide") << " regions, " << n_threads << " threads";
        }
    }
}
