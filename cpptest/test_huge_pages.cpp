/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// Transparent huge pages for callers' output buffers (huge_pages.h): the hints
// may change how memory is backed, never what it holds.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "huge_pages.h"

#ifdef __linux__
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

struct HugePagesModeGuard
{
    HugePagesMode previous = huge_pages_mode();
    ~HugePagesModeGuard() { set_huge_pages_mode(previous); }
};

const std::string madvise_enabled = "always [madvise] never";
const std::string madvise_defrag = "always defer defer+madvise [madvise] never";
// 200 free 4 MiB blocks: 400 huge pages, of which a quarter is left to others.
const std::string buddyinfo = "Node 0, zone   Normal 0 0 0 0 0 0 0 0 0 0 200\n";
constexpr size_t hp2 = size_t(2) << 20;
constexpr size_t free_bytes = 300 * hp2;
constexpr size_t unlimited = std::numeric_limits<size_t>::max();

HugePageBudgets plan(HugePagesMode mode, const std::string& enabled, size_t threads, const std::string& defrag = madvise_defrag)
{
    return huge_page_plan_from(mode, enabled, defrag, buddyinfo, threads, 4096, hp2);
}

constexpr size_t big = output_huge_pages_min_bytes + (size_t(5) << 20) + 123;

void fill_pattern(unsigned char* p, size_t n)
{
    for(size_t ii = 0; ii < n; ii++)
        p[ii] = static_cast<unsigned char>(ii * 2654435761u >> 24);
}

bool has_pattern(const unsigned char* p, size_t n)
{
    for(size_t ii = 0; ii < n; ii++)
        if(p[ii] != static_cast<unsigned char>(ii * 2654435761u >> 24))
            return false;
    return true;
}

} // namespace

TEST(HugePages, OffTurnsPreparationOff)
{
    HugePagesModeGuard guard;
    std::vector<unsigned char> buf(big);
    set_huge_pages_mode(HugePagesMode::Off);
    EXPECT_EQ(huge_pages_mode(), HugePagesMode::Off);
    EXPECT_EQ(prepare_output_columns({{buf.data(), buf.size()}}, 1), 0u);
    const HugePageBudgets b = huge_page_plan(1);
    EXPECT_EQ(b.mark, 0u);
    EXPECT_EQ(b.fill, 0u);
}

TEST(HugePages, ParseModeNames)
{
    EXPECT_EQ(parse_huge_pages_mode("AUTO", HugePagesMode::Off), HugePagesMode::Auto);
    EXPECT_EQ(parse_huge_pages_mode("on", HugePagesMode::Off), HugePagesMode::On);
    EXPECT_EQ(parse_huge_pages_mode("1", HugePagesMode::Off), HugePagesMode::On);
    EXPECT_EQ(parse_huge_pages_mode("Off", HugePagesMode::On), HugePagesMode::Off);
    EXPECT_EQ(parse_huge_pages_mode("0", HugePagesMode::On), HugePagesMode::Off);
    EXPECT_EQ(parse_huge_pages_mode("maybe", HugePagesMode::On), HugePagesMode::On);
    EXPECT_EQ(parse_huge_pages_mode("", HugePagesMode::Auto), HugePagesMode::Auto);
    EXPECT_STREQ(huge_pages_mode_name(HugePagesMode::On), "on");
}

TEST(HugePages, AutoMarksWithinBudgetForFewThreadsAndNeverFills)
{
    for(size_t threads : {size_t(1), size_t(2), huge_pages_auto_max_threads})
    {
        const HugePageBudgets b = plan(HugePagesMode::Auto, madvise_enabled, threads);
        EXPECT_EQ(b.mark, free_bytes) << threads;
        EXPECT_EQ(b.fill, 0u) << threads;
    }
}

TEST(HugePages, AutoLeavesMemoryAloneForManyThreads)
{
    for(size_t threads : {huge_pages_auto_max_threads + 1, size_t(16)})
    {
        const HugePageBudgets b = plan(HugePagesMode::Auto, madvise_enabled, threads);
        EXPECT_EQ(b.mark, 0u) << threads;
        EXPECT_EQ(b.fill, 0u) << threads;
    }
}

TEST(HugePages, AutoMarksNothingOnFragmentedMemory)
{
    const HugePageBudgets b = huge_page_plan_from(HugePagesMode::Auto, madvise_enabled, madvise_defrag,
                                                  "Node 0, zone   Normal 9 9 9 9 9 9 9 9 9 0 0\n", 1, 4096, hp2);
    EXPECT_EQ(b.mark, 0u);
    EXPECT_EQ(b.fill, 0u);
}

TEST(HugePages, OnIgnoresBudgetAndFillsForManyThreads)
{
    HugePageBudgets b = huge_page_plan_from(HugePagesMode::On, madvise_enabled, madvise_defrag,
                                            "Node 0, zone   Normal 9 9 9 9 9 9 9 9 9 0 0\n", 1, 4096, hp2);
    EXPECT_EQ(b.mark, unlimited);
    EXPECT_EQ(b.fill, 0u);
    b = plan(HugePagesMode::On, madvise_enabled, 16);
    EXPECT_EQ(b.mark, unlimited);
    EXPECT_EQ(b.fill, unlimited);
}

TEST(HugePages, OffAndNeverPlanNothing)
{
    for(size_t threads : {size_t(1), size_t(16)})
    {
        HugePageBudgets b = plan(HugePagesMode::Off, madvise_enabled, threads);
        EXPECT_EQ(b.mark + b.fill, 0u);
        for(HugePagesMode mode : {HugePagesMode::Auto, HugePagesMode::On})
        {
            b = plan(mode, "always madvise [never]", threads);
            EXPECT_EQ(b.mark + b.fill, 0u);
        }
    }
}

TEST(HugePages, AlwaysFillsWithoutMarking)
{
    for(HugePagesMode mode : {HugePagesMode::Auto, HugePagesMode::On})
    {
        const HugePageBudgets b = plan(mode, "[always] madvise never", 8);
        EXPECT_EQ(b.mark, 0u);
        EXPECT_EQ(b.fill, free_bytes);
    }
}

TEST(HugePages, ScopedGuardSuppressesOnThisThreadOnly)
{
    std::vector<unsigned char> buf(big);
    {
        ScopedNoOutputHugePages outer;
        {
            ScopedNoOutputHugePages inner;
        }
        // Still suppressed after the inner guard ends.
        EXPECT_EQ(prepare_output_columns({{buf.data(), buf.size()}}, 4), 0u);
    }
}

TEST(HugePages, SmallAndMissingColumnsLeftAlone)
{
    std::vector<unsigned char> small(output_huge_pages_min_bytes - 1);
    EXPECT_EQ(prepare_output_columns({{small.data(), small.size()}, {nullptr, big}}, 4), 0u);
}

#ifdef __linux__

// Whether this kernel has MADV_POPULATE_WRITE (5.14); without it populating
// writes a zero to every huge page, which is fine for extraction (it overwrites
// them) but not for a check that contents survive.
static bool kernel_populates_in_place()
{
    const size_t page = base_page_size();
    void* p = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if(p == MAP_FAILED)
        return false;
    const bool ok = madvise(p, page, MADV_POPULATE_WRITE) == 0;
    munmap(p, page);
    return ok;
}

TEST(HugePages, HintAndPopulateKeepContentsOfAnonymousMemory)
{
    if(!kernel_populates_in_place())
        GTEST_SKIP() << "no MADV_POPULATE_WRITE";
    // Unaligned on purpose, as malloc returns it.
    std::vector<unsigned char> buf(big + 4096);
    unsigned char* p = buf.data() + 17;
    fill_pattern(p, big);
    // Unlimited budgets, so that marking and populating do happen where THP is on.
    const size_t hinted = hint_huge_pages(p, big, std::numeric_limits<size_t>::max());
    populate_huge_pages(p, big, hinted, 4);
    EXPECT_LE(hinted, big);
    EXPECT_EQ(hinted % huge_page_size(), 0u);
    EXPECT_TRUE(has_pattern(p, big));
    // Through the plan as extraction does, in every mode.
    HugePagesModeGuard guard;
    for(HugePagesMode mode : {HugePagesMode::Auto, HugePagesMode::On, HugePagesMode::Off})
    {
        set_huge_pages_mode(mode);
        for(size_t threads : {size_t(1), size_t(8)})
            prepare_output_columns({{p, big}}, threads);
    }
    EXPECT_TRUE(has_pattern(p, big));
}

TEST(HugePages, FileBackedMappingKeepsContents)
{
    if(!kernel_populates_in_place())
        GTEST_SKIP() << "no MADV_POPULATE_WRITE";
    const std::string path = (std::filesystem::temp_directory_path() / ("opentims_hp_" + std::to_string(getpid()))).string();
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    ASSERT_GE(fd, 0);
    unlink(path.c_str());
    ASSERT_EQ(ftruncate(fd, static_cast<off_t>(big)), 0);
    void* m = mmap(nullptr, big, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    ASSERT_NE(m, MAP_FAILED);
    unsigned char* p = static_cast<unsigned char*>(m);
    fill_pattern(p, big);
    HugePagesModeGuard guard;
    set_huge_pages_mode(HugePagesMode::On);
    prepare_output_columns({{p, big}}, 8);
    hint_huge_pages(p, big, std::numeric_limits<size_t>::max()); // fails or not: harmless
    EXPECT_TRUE(has_pattern(p, big));
    munmap(m, big);
}

TEST(HugePages, PreparationStaysInsideTheColumn)
{
    if(!kernel_populates_in_place())
        GTEST_SKIP() << "no MADV_POPULATE_WRITE";
    // Bytes around the column must survive whatever happens to it.
    std::vector<unsigned char> buf(big + (size_t(8) << 20));
    fill_pattern(buf.data(), buf.size());
    unsigned char* col = buf.data() + (size_t(3) << 20) + 5;
    HugePagesModeGuard guard;
    set_huge_pages_mode(HugePagesMode::On);
    prepare_output_columns({{col, big}}, 8);
    EXPECT_TRUE(has_pattern(buf.data(), buf.size()));
}

#endif

#include "thread_mgr.h"

// Between extractions a Bruker threading manager is in converter threading and
// says 1 thread; huge page plans must go by the threads extraction will use.
TEST(HugePages, PlannedThreadsIgnoreConverterThreading)
{
    BrukerThreadingManager bruker(ThreadingManager::get_instance(), OPENTIMS_TEST_BRUKER_MODULE);
    bruker.set_num_threads(8);
    bruker.set_converter_threading();
    EXPECT_EQ(bruker.get_no_opentims_threads(), 1u);
    EXPECT_EQ(bruker.get_no_opentims_threads_planned(), size_t(8 * 1.2));
    bruker.set_opentims_threading();
    EXPECT_EQ(bruker.get_no_opentims_threads(), bruker.get_no_opentims_threads_planned());
    bruker.set_shared_threading();
    EXPECT_LE(bruker.get_no_opentims_threads(), bruker.get_no_opentims_threads_planned());
}
