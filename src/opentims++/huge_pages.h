/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

#pragma once

// Transparent huge pages for extraction outputs (Linux; elsewhere all of this
// does nothing).
//
// Extraction writes gigabytes of fresh memory, and with 4 KiB pages faulting it
// in and missing the TLB on it cost a third of a full query (solace, THP
// "madvise": 2.13 s against 1.33 s with huge pages). Kernels set to "madvise"
// give huge pages only to memory marked MADV_HUGEPAGE; but under the default
// defrag=madvise, faults on marked memory compact and reclaim RAM on the spot
// when no free huge page is at hand, which on fragmented memory made queries
// 2-6x slower. So memory is marked only as far as free huge pages reach
// (huge_page_budgets_from(), from /proc/buddyinfo).
//
// The Python module allocates its own output arrays this way. The core applies
// the same to callers' output columns (prepare_output_columns(), called by
// extract_frames() and extract_frames_slice()), from 32 MiB per column up:
// glibc's malloc maps blocks that large on their own, so a mark does not spread
// to heap memory that later allocations reuse. madvise() never changes memory
// contents, and fails harmlessly on file-backed and other unsuitable mappings;
// only marked memory is populated, and only within the bytes extraction then
// overwrites.
//
// Whether that pays depends on the number of extraction threads. With up to 4,
// marked memory without populating was fastest (solace, i7-11850H, 2.6-5.9 GB
// queries: 1-2 threads 24-37% faster than 4 KiB pages, 4 threads up to 18%).
// From 8 threads extraction is bound by memory bandwidth, and 4 KiB pages won:
// marked memory then made threads race to fault the same huge pages (up to 3.3x
// slower), and populating it first, which zeroes it all before extraction
// writes it again, still cost 30-70%. Hence three modes (HugePagesMode):
// - Auto (default): mark, within the free-block budget and without populating,
//   only for extractions of up to huge_pages_auto_max_threads threads;
// - On: mark regardless of budget and threads, and populate first above
//   huge_pages_auto_max_threads threads (faster than marking alone there); faults
//   may then compact memory, on fragmented machines at great cost;
// - Off: never touch output memory.
// Set by set_huge_pages_mode(), or by the environment variable
// OPENTIMS_HUGE_PAGES=auto|on|off, read at the first extraction.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#ifdef __linux__
#include <sys/mman.h>
#include <unistd.h>
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23 // Linux 5.14; older kernels refuse it with EINVAL
#endif
#endif

//! How extraction outputs get transparent huge pages: see huge_pages.h.
enum class HugePagesMode
{
    Auto,
    On,
    Off
};

//! Extraction thread counts up to which HugePagesMode::Auto takes huge pages.
constexpr size_t huge_pages_auto_max_threads = 4;

//! The mode named by "auto", "on" or "off" (also 1/0, true/false, yes/no, case-insensitive); def otherwise.
inline HugePagesMode parse_huge_pages_mode(std::string name, HugePagesMode def)
{
    for(char& c : name)
        if(c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    if(name == "auto")
        return HugePagesMode::Auto;
    if(name == "on" || name == "1" || name == "true" || name == "yes" || name == "force")
        return HugePagesMode::On;
    if(name == "off" || name == "0" || name == "false" || name == "no")
        return HugePagesMode::Off;
    return def;
}

inline const char* huge_pages_mode_name(HugePagesMode mode)
{
    return mode == HugePagesMode::On ? "on" : mode == HugePagesMode::Off ? "off" : "auto";
}

namespace opentims_huge_pages_detail
{
inline std::atomic<HugePagesMode>& mode_setting()
{
    static std::atomic<HugePagesMode> mode{[] {
#ifdef __linux__
        const char* v = std::getenv("OPENTIMS_HUGE_PAGES");
        return v == nullptr ? HugePagesMode::Auto : parse_huge_pages_mode(v, HugePagesMode::Auto);
#else
        return HugePagesMode::Auto;
#endif
    }()};
    return mode;
}

inline bool& suppressed_on_this_thread()
{
    static thread_local bool suppressed = false;
    return suppressed;
}
} // namespace opentims_huge_pages_detail

//! The current mode (see huge_pages.h); Auto unless set or OPENTIMS_HUGE_PAGES says otherwise.
inline HugePagesMode huge_pages_mode() { return opentims_huge_pages_detail::mode_setting().load(std::memory_order_relaxed); }

//! Set the mode for all threads.
inline void set_huge_pages_mode(HugePagesMode mode) { opentims_huge_pages_detail::mode_setting().store(mode, std::memory_order_relaxed); }

//! While one lives, extraction on this thread leaves its output buffers alone:
//! for callers that prepared them already (the Python module's own arrays).
class ScopedNoOutputHugePages
{
    bool previous;
 public:
    ScopedNoOutputHugePages() : previous(opentims_huge_pages_detail::suppressed_on_this_thread())
    { opentims_huge_pages_detail::suppressed_on_this_thread() = true; }
    ~ScopedNoOutputHugePages() { opentims_huge_pages_detail::suppressed_on_this_thread() = previous; }
    ScopedNoOutputHugePages(const ScopedNoOutputHugePages&) = delete;
    ScopedNoOutputHugePages& operator=(const ScopedNoOutputHugePages&) = delete;
};

// The size of a transparent huge page: 2 MiB on x86-64 and on arm64 with 4 KiB
// pages, 32 MiB with 16 KiB pages (e.g. Asahi), 512 MiB with 64 KiB pages.
inline size_t huge_page_size()
{
#ifdef __linux__
    static const size_t size = [] {
        std::ifstream f("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size");
        size_t v = 0;
        if(f >> v && v != 0 && (v & (v - 1)) == 0)
            return v;
        return size_t(2) << 20;
    }();
    return size;
#else
    return size_t(2) << 20;
#endif
}

inline size_t base_page_size()
{
#ifdef __linux__
    const long v = sysconf(_SC_PAGESIZE);
    return v > 0 ? static_cast<size_t>(v) : 4096;
#else
    return 4096;
#endif
}

// The value in brackets of a sysfs choice, e.g. "always [madvise] never".
inline std::string selected_choice(const std::string& text)
{
    const size_t open = text.find('[');
    const size_t close = text.find(']', open);
    if(open == std::string::npos || close == std::string::npos)
        return std::string();
    return text.substr(open + 1, close - open - 1);
}

// Bytes of free huge pages that may be taken without making anyone compact or
// reclaim memory, from the contents of /proc/buddyinfo.
inline size_t free_huge_page_bytes(const std::string& buddyinfo, size_t page_size, size_t huge_size)
{
    // The buddy order of one huge page: 9 for 2 MiB over 4 KiB pages.
    int huge_order = 0;
    while((page_size << huge_order) < huge_size)
        huge_order++;
    // Free blocks of a huge page or more ("Node 0, zone Normal c0 c1 ... c10"),
    // in every zone: on arm64 the DMA zone may hold all of RAM (Apple silicon
    // under Asahi); on x86-64 it is 16 MiB, a few blocks at most.
    size_t blocks = 0;
    std::istringstream lines(buddyinfo);
    std::string line;
    while(std::getline(lines, line))
    {
        std::istringstream fields(line);
        std::string node, node_id, zone_word, zone;
        if(!(fields >> node >> node_id >> zone_word >> zone) || node != "Node" || zone_word != "zone")
            continue;
        size_t count;
        for(int order = 0; fields >> count; order++)
            if(order >= huge_order && order < huge_order + 20)
                blocks += count << (order - huge_order);
    }
    // Leave a quarter, and at least 16 blocks, to everyone else.
    const size_t spare = (std::max)(blocks / 4, size_t(16));
    return blocks > spare ? (blocks - spare) * huge_size : 0;
}

// Two budgets, from the contents of /sys/kernel/mm/transparent_hugepage/{enabled,defrag}
// and /proc/buddyinfo:
// - mark: how many bytes of fresh memory may be marked MADV_HUGEPAGE without
//   making page faults compact or reclaim memory;
// - fill: how many bytes of fresh memory will be backed by huge pages, marked
//   or not, from free ones: those are populated before extraction.
struct HugePageBudgets
{
    size_t mark;
    size_t fill;
};

inline HugePageBudgets huge_page_budgets_from(const std::string& enabled, const std::string& defrag, const std::string& buddyinfo,
                                              size_t page_size, size_t huge_size)
{
    if(page_size == 0 || huge_size < page_size || (page_size & (page_size - 1)) != 0 || (huge_size & (huge_size - 1)) != 0)
        return {0, 0};
    // Only with 4 KiB base pages: with 2 MiB pages random access to the arrays
    // afterwards ran 1.25-1.5x faster on x86-64, while with 16 KiB pages (Apple M1
    // under Asahi, 32 MiB huge pages) filling them took twice as long and random
    // access gained 10% at most.
    if(page_size != 4096)
        return {0, 0};
    const std::string thp = selected_choice(enabled);
    // always: unmarked memory gets huge pages anyway, and marking it would let
    // faults compact (defrag=madvise); as far as free ones reach, fill it.
    if(thp == "always")
        return {0, free_huge_page_bytes(buddyinfo, page_size, huge_size)};
    // never, or unknown: the mark does nothing.
    if(thp != "madvise")
        return {0, 0};
    const std::string mode = selected_choice(defrag);
    if(mode == "defer" || mode == "never") // faults never compact here
        return {std::numeric_limits<size_t>::max(), free_huge_page_bytes(buddyinfo, page_size, huge_size)};
    if(mode != "madvise" && mode != "defer+madvise" && mode != "always")
        return {0, 0};
    const size_t free_bytes = free_huge_page_bytes(buddyinfo, page_size, huge_size);
    return {free_bytes, free_bytes};
}

// What to do for an extraction on `threads` threads in `mode`: how many bytes
// of fresh output memory to mark MADV_HUGEPAGE, and how many to populate first
// (see the top of this file), from the contents of the sysfs files and
// /proc/buddyinfo as for huge_page_budgets_from().
inline HugePageBudgets huge_page_plan_from(HugePagesMode mode, const std::string& enabled, const std::string& defrag,
                                           const std::string& buddyinfo, size_t threads,
                                           size_t page_size, size_t huge_size)
{
    if(mode == HugePagesMode::Off)
        return {0, 0};
    const HugePageBudgets budgets = huge_page_budgets_from(enabled, defrag, buddyinfo, page_size, huge_size);
    const std::string thp = selected_choice(enabled);
    // always: nothing is marked; memory is populated as far as free blocks
    // reach, so that threads do not race to fault huge pages they get anyway.
    if(thp == "always")
        return budgets;
    if(thp != "madvise")
        return {0, 0};
    if(mode == HugePagesMode::On)
        return {std::numeric_limits<size_t>::max(),
                threads > huge_pages_auto_max_threads ? std::numeric_limits<size_t>::max() : 0};
    if(threads > huge_pages_auto_max_threads)
        return {0, 0};
    return {budgets.mark, 0};
}

// The plan for the current mode and this machine's state.
inline HugePageBudgets huge_page_plan([[maybe_unused]] size_t threads)
{
#ifdef __linux__
    const HugePagesMode mode = huge_pages_mode();
    if(mode == HugePagesMode::Off)
        return {0, 0};
    auto slurp = [](const char* path) {
        std::ifstream f(path);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };
    return huge_page_plan_from(mode,
                               slurp("/sys/kernel/mm/transparent_hugepage/enabled"),
                               slurp("/sys/kernel/mm/transparent_hugepage/defrag"),
                               slurp("/proc/buddyinfo"),
                               threads, base_page_size(), huge_page_size());
#else
    return {0, 0};
#endif
}

#ifdef __linux__
// The whole huge pages of [data, data + nbytes), from the first, up to budget bytes.
inline std::pair<uintptr_t, size_t> huge_page_span(void* data, size_t nbytes, size_t budget)
{
    const size_t hp = huge_page_size();
    const uintptr_t begin = (reinterpret_cast<uintptr_t>(data) + hp - 1) & ~(hp - 1);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(data) + nbytes) & ~(hp - 1);
    if(end <= begin)
        return {begin, 0};
    return {begin, (std::min)(size_t(end - begin), budget & ~(hp - 1))};
}
#endif

// Mark the whole huge pages of [data, data + nbytes), from the first and up to
// budget bytes, MADV_HUGEPAGE. Returns the number of bytes marked.
inline size_t hint_huge_pages([[maybe_unused]] void* data, [[maybe_unused]] size_t nbytes, [[maybe_unused]] size_t budget)
{
#ifdef __linux__
    const auto [begin, len] = huge_page_span(data, nbytes, budget);
    if(len == 0 || madvise(reinterpret_cast<void*>(begin), len, MADV_HUGEPAGE) != 0)
        return 0;
    return len;
#else
    return 0;
#endif
}

// Back the whole huge pages of [data, data + nbytes), from the first and up to
// budget bytes, now, with up to max_threads threads, each taking whole huge
// pages, so that no two of them fault on the same one: when they do, the
// kernel allocates and zeroes a huge page for each before it keeps one (3.6
// zeroed per one kept with 8 threads; see opentims_pybind11.cpp, above OutputBlock). Returns the number of bytes populated.
inline size_t populate_huge_pages([[maybe_unused]] void* data, [[maybe_unused]] size_t nbytes,
                                  [[maybe_unused]] size_t budget, [[maybe_unused]] size_t max_threads)
{
#ifdef __linux__
    const size_t hp = huge_page_size();
    const auto [begin, len] = huge_page_span(data, nbytes, budget);
    if(len == 0)
        return 0;
    auto populate = [hp](uintptr_t from, size_t bytes) {
        if(madvise(reinterpret_cast<void*>(from), bytes, MADV_POPULATE_WRITE) == 0)
            return;
        if(errno != EINVAL) // e.g. out of memory: leave the rest to page faults
            return;
        // Before Linux 5.14: a write to every huge page faults it in whole.
        for(uintptr_t p = from; p < from + bytes; p += hp)
            *reinterpret_cast<volatile char*>(p) = 0;
    };
    // At least 32 MiB a thread, so that starting threads costs little next to filling.
    const size_t pages = len / hp;
    const size_t min_pages = (std::max)(size_t(1), (size_t(32) << 20) / hp);
    const size_t n_threads = (std::max)(size_t(1), (std::min)(max_threads, pages / min_pages));
    std::vector<std::thread> threads;
    size_t first = 0;
    for(size_t ii = 0; ii < n_threads; ii++)
    {
        const size_t last = pages * (ii + 1) / n_threads;
        const uintptr_t from = begin + first * hp;
        const size_t bytes = (last - first) * hp;
        first = last;
        if(ii + 1 < n_threads)
        {
            try
            {
                threads.emplace_back(populate, from, bytes);
                continue;
            }
            catch(const std::system_error&)
            {
                // no thread to be had: do it here
            }
        }
        populate(from, bytes);
    }
    for(auto& t : threads)
        t.join();
    return len;
#else
    return 0;
#endif
}


//! Smallest output column prepare_output_columns() touches.
constexpr size_t output_huge_pages_min_bytes = size_t(32) << 20;

// Prepare callers' output columns ({data, bytes extraction will write}; nullptr
// for columns not wanted) for an extraction on `threads` threads, following
// huge_page_plan(): mark them, and populate what was marked if the plan says so.
// Columns under output_huge_pages_min_bytes are left alone, as is everything on
// a thread holding a ScopedNoOutputHugePages. Returns the bytes marked.
inline size_t prepare_output_columns([[maybe_unused]] std::initializer_list<std::pair<void*, size_t>> columns,
                                     [[maybe_unused]] size_t threads)
{
#ifdef __linux__
    if(huge_pages_mode() == HugePagesMode::Off || opentims_huge_pages_detail::suppressed_on_this_thread())
        return 0;
    bool any = false;
    for(const auto& c : columns)
        any = any || (c.first != nullptr && c.second >= output_huge_pages_min_bytes);
    if(!any)
        return 0;
    HugePageBudgets plan = huge_page_plan(threads);
    size_t marked = 0;
    for(const auto& c : columns)
    {
        // Under enabled=always nothing is marked, and callers' memory is left
        // alone: it gets huge pages anyway.
        if(c.first == nullptr || c.second < output_huge_pages_min_bytes || plan.mark == 0)
            continue;
        const size_t hinted = hint_huge_pages(c.first, c.second, plan.mark);
        plan.mark -= hinted;
        marked += hinted;
        if(threads > 1 && hinted > 0 && plan.fill > 0)
            plan.fill -= populate_huge_pages(c.first, c.second, (std::min)(plan.fill, hinted), threads);
    }
    return marked;
#else
    return 0;
#endif
}
