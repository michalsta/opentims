/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include "platform.h"
#ifdef __linux__
#include <sys/mman.h>
#include <unistd.h>
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23 // Linux 5.14; older kernels refuse it with EINVAL
#endif
#endif
#include "opentims_all.h"
#include "simd_kernels.h"

namespace py = pybind11;
using namespace pybind11::literals;

enum class ConversionMethod {
    Default,
    Bruker,
    OpenSource,
    NoConversion
};

static std::string bruker_so_path;
static bool bruker_so_initialized = false;


// Arrays passed in from Python for input: converted (copied if needed) to a
// contiguous array of the type C++ reads, so strides and dtypes cannot be misread.
template<typename T> using input_array = py::array_t<T, py::array::c_style | py::array::forcecast>;

static bool is_contiguous(const py::buffer_info& info, bool fortran_order)
{
    if(info.size == 0)
        return true; // strides of empty arrays are arbitrary
    py::ssize_t expected_stride = info.itemsize;
    for(py::ssize_t ii = 0; ii < info.ndim; ii++)
    {
        const py::ssize_t dim = fortran_order ? ii : info.ndim - 1 - ii;
        if(info.shape[dim] != 1 && info.strides[dim] != expected_stride)
            return false;
        expected_stride *= info.shape[dim];
    }
    return true;
}

// Validate a caller-provided output buffer, which C++ fills through a raw pointer:
// it must have the right dtype, be writable, contiguous (column-major for the 2D
// matrix outputs) and hold at least min_size elements. If optional, an empty
// buffer means "do not compute this column" and yields nullptr.
template<typename T> T* get_ptr(py::buffer& buf, const char* name, size_t min_size, bool optional = true, bool fortran_order = false)
{
    py::buffer_info info = buf.request();
    if(optional && info.size == 0)
        return nullptr;
    const std::string prefix = std::string("Output array '") + name + "' ";
    if(!info.item_type_is_equivalent_to<T>())
        throw py::type_error(prefix + "must have dtype " + py::str(py::dtype::of<T>()).cast<std::string>());
    if(info.readonly)
        throw py::value_error(prefix + "is read-only");
    if(!is_contiguous(info, fortran_order))
        throw py::value_error(prefix + (fortran_order ? "must be Fortran-contiguous (column-major)" : "must be contiguous") + "; pass a copy, e.g. np.ascontiguousarray()");
    if(static_cast<size_t>(info.size) < min_size)
        throw py::value_error(prefix + "is too small: holds " + std::to_string(info.size) + " elements, needs " + std::to_string(min_size));
    return static_cast<T*>(info.ptr);
}

// Output arrays of extraction (opentimspy.opentims._empty_arrays).
//
// On Linux numpy marks large allocations MADV_HUGEPAGE, and so does glibc's
// malloc in some distributions (Fedora 45: glibc.malloc.hugetlb on by default).
// Under the kernel's default defrag=madvise, the first touch of every huge page
// of such memory compacts and reclaims RAM on the spot when no free huge page is
// at hand: on fragmented memory a 2 GB query ran 2-6x slower for it, and evicted
// cached files. So large arrays are mappings of their own, marked only as far as
// free huge pages reach (huge_page_budgets), so that the mark never has to
// compact; and only with 4 KiB base pages, where huge pages pay: with 2 MiB pages
// random access to the arrays afterwards (fancy indexing, argsort) ran 1.25-1.5x
// faster on x86-64, while with 16 KiB pages (Apple M1 under Asahi, 32 MiB huge
// pages) filling them took twice as long and random access gained 10% at most.
//
// Two more things decide how fast the arrays fill:
//
// - Extraction threads write neighbouring frames, so several of them often
//   touch the same 2 MiB of an array before it is backed. The kernel then
//   allocates and zeroes a huge page for each of them before it checks which
//   one gets mapped, and frees the others: in a 3.3 GB query with 8 threads,
//   3.6 huge pages were zeroed for every one kept, and the faults took more
//   time than the rest of the query. Columns that all start on a huge page
//   boundary cross the next ones at the same peaks, and made it 4.4. So the
//   part of an array that will get huge pages is populated here, before a
//   threaded extraction, split between threads by whole huge pages
//   (populate_huge_pages): the 8-thread query then took 0.41 s, against 0.66-0.71
//   with numpy's arrays and 0.74-0.76 with aligned ones not filled. With 4
//   threads, which raced far less, it was 3% slower than without filling.
// - Queries of a few to tens of MiB in a loop: a fresh mapping faults in every
//   page each time, where numpy's arrays came from malloc's heap, mostly already
//   backed. So mappings of up to 32 MiB (malloc's largest heap allocation, as
//   glibc maps larger ones afresh too) are kept when their arrays die, up to
//   128 MiB in all, and reused (MappingCache). Extraction has written all of
//   it, so it stays backed, and a mark on it makes no page fault again.

// The size of a transparent huge page: 2 MiB on x86-64 and on arm64 with 4 KiB
// pages, 32 MiB with 16 KiB pages (e.g. Asahi), 512 MiB with 64 KiB pages.
static size_t huge_page_size()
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

[[maybe_unused]] static size_t base_page_size()
{
#ifdef __linux__
    const long v = sysconf(_SC_PAGESIZE);
    return v > 0 ? static_cast<size_t>(v) : 4096;
#else
    return 4096;
#endif
}

#ifdef __linux__
// Mappings of dead output arrays, kept for the next ones (see the top of this
// section). Thread-safe: arrays may die on any thread.
class MappingCache
{
    std::mutex mutex;
    std::vector<std::pair<void*, size_t>> kept; // oldest first
    size_t total = 0;

 public:
    static constexpr size_t max_entry = size_t(32) << 20;
    static constexpr size_t max_total = size_t(128) << 20;

    // Never destroyed: arrays may outlive static destructors at exit.
    static MappingCache& instance()
    {
        static MappingCache* cache = new MappingCache();
        return *cache;
    }

    // The smallest kept mapping of len bytes or more, if it is at most twice
    // that; {nullptr, 0} if none. Mappings of two huge pages or more are
    // aligned to one, as allocate() makes them.
    std::pair<void*, size_t> take(size_t len)
    {
        if(len > max_entry)
            return {nullptr, 0};
        std::lock_guard<std::mutex> lock(mutex);
        size_t best = kept.size();
        for(size_t ii = 0; ii < kept.size(); ii++)
            if(kept[ii].second >= len && kept[ii].second / 2 <= len && (best == kept.size() || kept[ii].second < kept[best].second))
                best = ii;
        if(best == kept.size())
            return {nullptr, 0};
        const auto found = kept[best];
        kept.erase(kept.begin() + best);
        total -= found.second;
        return found;
    }

    void put(void* data, size_t len)
    {
        if(len > max_entry)
        {
            munmap(data, len);
            return;
        }
        std::lock_guard<std::mutex> lock(mutex);
        kept.emplace_back(data, len);
        total += len;
        while(total > max_total)
        {
            munmap(kept.front().first, kept.front().second);
            total -= kept.front().second;
            kept.erase(kept.begin());
        }
    }

    // Unmaps every kept mapping; returns the bytes they held.
    size_t clear()
    {
        std::lock_guard<std::mutex> lock(mutex);
        for(const auto& m : kept)
            munmap(m.first, m.second);
        kept.clear();
        const size_t held = total;
        total = 0;
        return held;
    }
};
#endif

// Memory for an output array. Blocks of 4 MiB or more are mappings of their
// own, so that neither numpy's nor malloc's huge page mark reaches them, and so
// that a mark of ours stays with memory that is already backed (on the malloc
// heap it would reach memory that later allocations fault in). Blocks of two
// huge pages or more are aligned to a huge page, so that all of them may be
// backed by huge pages.
struct OutputBlock
{
    void* data;
    size_t mapped; // 0: from std::malloc
    bool reused;   // a kept mapping, already backed

    static OutputBlock* allocate(size_t nbytes)
    {
#ifdef __linux__
        const size_t hp = huge_page_size();
        const size_t page = base_page_size();
        if(nbytes >= (size_t(4) << 20) && nbytes <= std::numeric_limits<size_t>::max() - 2 * hp)
        {
            const size_t align = nbytes >= 2 * hp ? hp : page;
            const size_t len = (nbytes + align - 1) & ~(align - 1);
            const auto kept = MappingCache::instance().take(len);
            if(kept.first != nullptr)
                return new OutputBlock{kept.first, kept.second, true};
            const size_t slack = align - page; // extra mapped so that an aligned start exists
            void* p = mmap(nullptr, len + slack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if(p == MAP_FAILED)
                throw std::bad_alloc();
            const uintptr_t raw = reinterpret_cast<uintptr_t>(p);
            const uintptr_t aligned = (raw + align - 1) & ~(align - 1);
            if(aligned > raw)
                munmap(p, aligned - raw);
            if(raw + len + slack > aligned + len)
                munmap(reinterpret_cast<void*>(aligned + len), raw + len + slack - (aligned + len));
            return new OutputBlock{reinterpret_cast<void*>(aligned), len, false};
        }
#endif
        void* p = std::malloc((std::max)(nbytes, size_t(1)));
        if(p == nullptr)
            throw std::bad_alloc();
        return new OutputBlock{p, 0, false};
    }

    static void release(void* block)
    {
        OutputBlock* b = static_cast<OutputBlock*>(block);
#ifdef __linux__
        if(b->mapped != 0)
            MappingCache::instance().put(b->data, b->mapped);
        else
#endif
            std::free(b->data);
        delete b;
    }
};

// The value in brackets of a sysfs choice, e.g. "always [madvise] never".
static std::string selected_choice(const std::string& text)
{
    const size_t open = text.find('[');
    const size_t close = text.find(']', open);
    if(open == std::string::npos || close == std::string::npos)
        return std::string();
    return text.substr(open + 1, close - open - 1);
}

// Bytes of free huge pages that may be taken without making anyone compact or
// reclaim memory, from the contents of /proc/buddyinfo.
static size_t free_huge_page_bytes(const std::string& buddyinfo, size_t page_size, size_t huge_size)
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

static HugePageBudgets huge_page_budgets_from(const std::string& enabled, const std::string& defrag, const std::string& buddyinfo,
                                              size_t page_size, size_t huge_size)
{
    if(page_size == 0 || huge_size < page_size || (page_size & (page_size - 1)) != 0 || (huge_size & (huge_size - 1)) != 0)
        return {0, 0};
    // Only with 4 KiB base pages: see the top of this section.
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

static HugePageBudgets huge_page_budgets()
{
#ifdef __linux__
    auto slurp = [](const char* path) {
        std::ifstream f(path);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };
    return huge_page_budgets_from(slurp("/sys/kernel/mm/transparent_hugepage/enabled"),
                                  slurp("/sys/kernel/mm/transparent_hugepage/defrag"),
                                  slurp("/proc/buddyinfo"),
                                  base_page_size(), huge_page_size());
#else
    return {0, 0};
#endif
}

#ifdef __linux__
// The whole huge pages of [data, data + nbytes), from the first, up to budget bytes.
static std::pair<uintptr_t, size_t> huge_page_span(void* data, size_t nbytes, size_t budget)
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
static size_t hint_huge_pages([[maybe_unused]] void* data, [[maybe_unused]] size_t nbytes, [[maybe_unused]] size_t budget)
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
// pages, so that no two of them fault on the same one (see the top of this
// section). Returns the number of bytes populated.
static size_t populate_huge_pages([[maybe_unused]] void* data, [[maybe_unused]] size_t nbytes,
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

template<typename T>
std::unique_ptr<T*[]> extract_ptrs(std::vector<py::array_t<T> >& V, size_t size)
{
    std::unique_ptr<T*[]> A = std::make_unique<T*[]>(size);
    if(V.size() == size)
        for(size_t ii = 0; ii < size; ii++)
            A[ii] = V[ii].size() == 0 ? nullptr : V[ii].mutable_data();
    return A;
}

std::tuple<
    std::vector<py::array_t<uint32_t> >,
    std::vector<py::array_t<uint32_t> >,
    std::vector<py::array_t<uint32_t> >,
    std::vector<py::array_t<uint32_t> >,
    std::vector<py::array_t<double> >,
    std::vector<py::array_t<double> >,
    std::vector<py::array_t<double> >
>
extract_separate_frames(
    TimsDataHandle& dh,
    std::vector<uint32_t> frames_to_get,
    bool get_frame_ids,
    bool get_scan_ids,
    bool get_tofs,
    bool get_intensities,
    bool get_mzs,
    bool get_inv_ion_mobilities,
    bool get_retention_times)
{
    std::vector<py::array_t<uint32_t> > frame_ids;
    std::vector<py::array_t<uint32_t> > scan_ids;
    std::vector<py::array_t<uint32_t> > tofs;
    std::vector<py::array_t<uint32_t> > intensities;
    std::vector<py::array_t<double> > mzs;
    std::vector<py::array_t<double> > inv_ion_mobilities;
    std::vector<py::array_t<double> > retention_times;

    const size_t no_frames = frames_to_get.size();

    if(get_frame_ids) frame_ids.reserve(no_frames);
    if(get_scan_ids) scan_ids.reserve(no_frames);
    if(get_tofs) tofs.reserve(no_frames);
    if(get_intensities) intensities.reserve(no_frames);
    if(get_mzs) mzs.reserve(no_frames);
    if(get_inv_ion_mobilities) inv_ion_mobilities.reserve(no_frames);
    if(get_retention_times) retention_times.reserve(no_frames);

    for(uint32_t frame_id_to_get : frames_to_get)
    {
        TimsFrame& frame = dh.get_frame(frame_id_to_get);
        const uint32_t size = frame.num_peaks;

        if(get_frame_ids) frame_ids.push_back(py::array_t<uint32_t, py::array::c_style>(size));
        if(get_scan_ids) scan_ids.push_back(py::array_t<uint32_t, py::array::c_style>(size));
        if(get_tofs) tofs.push_back(py::array_t<uint32_t, py::array::c_style>(size));
        if(get_intensities) intensities.push_back(py::array_t<uint32_t, py::array::c_style>(size));
        if(get_mzs) mzs.push_back(py::array_t<double, py::array::c_style>(size));
        if(get_inv_ion_mobilities) inv_ion_mobilities.push_back(py::array_t<double, py::array::c_style>(size));
        if(get_retention_times) retention_times.push_back(py::array_t<double, py::array::c_style>(size));
    }

    dh.extract_frames(frames_to_get,
                      extract_ptrs<uint32_t>(frame_ids, no_frames).get(),
                      extract_ptrs<uint32_t>(scan_ids, no_frames).get(),
                      extract_ptrs<uint32_t>(tofs, no_frames).get(),
                      extract_ptrs<uint32_t>(intensities, no_frames).get(),
                      extract_ptrs<double>(mzs, no_frames).get(),
                      extract_ptrs<double>(inv_ion_mobilities, no_frames).get(),
                      extract_ptrs<double>(retention_times, no_frames).get()
                      );

    return {
        frame_ids,
        scan_ids,
        tofs,
        intensities,
        mzs,
        inv_ion_mobilities,
        retention_times
    };
}

PYBIND11_MODULE(opentimspy_cpp, m) {
    py::enum_<ConversionMethod>(m, "conversion_method")
        .value("Default", ConversionMethod::Default)
        .value("Bruker", ConversionMethod::Bruker)
        .value("OpenSource", ConversionMethod::OpenSource)
        .value("NoConversion", ConversionMethod::NoConversion);

    py::enum_<pressure_compensation_strategy>(m, "pressure_compensation_strategy")
        .value("NoPressureCompensation", pressure_compensation_strategy::NoPressureCompensation)
        .value("AnalyisGlobalPressureCompensation", pressure_compensation_strategy::AnalyisGlobalPressureCompensation)
        .value("PerFramePressureCompensation", pressure_compensation_strategy::PerFramePressureCompensation)
        .value("PerFramePressureCompensationWithMissingReference", pressure_compensation_strategy::PerFramePressureCompensationWithMissingReference);

    py::class_<TimsFrame>(m, "TimsFrame")
        .def_readonly("id", &TimsFrame::id)
        .def_readonly("num_scans", &TimsFrame::num_scans)
        .def_readonly("num_peaks", &TimsFrame::num_peaks)
        .def_readonly("msms_type", &TimsFrame::msms_type)
        .def_readonly("intensity_correction", &TimsFrame::intensity_correction)
        .def_readonly("time", &TimsFrame::time)

        .def("save_to_pybuffer",
            [](TimsFrame &m, py::buffer& b)
            {
                m.save_to_matrix_buffer(get_ptr<uint32_t>(b, "result", 4 * size_t(m.num_peaks), false, true));
            }
        );

    py::class_<TimsDataHandle>(m, "TimsDataHandle")
        .def(py::init<const std::string &, pressure_compensation_strategy>())
        .def(py::init([](const std::string& path, pressure_compensation_strategy pcs, ConversionMethod cm) {
            Tof2MzConverterFactory* tof_fac = nullptr;
            Scan2InvIonMobilityConverterFactory* im_fac = nullptr;
            switch(cm) {
                case ConversionMethod::Default:
                    break; // nullptr = use global default
                case ConversionMethod::Bruker:
                    if (!bruker_so_initialized)
                        throw std::runtime_error("conversion_method.Bruker requested but Bruker bridge has not been initialized (call setup_bruker_so first)");
                    tof_fac = &BrukerTof2MzConverterFactory::instance(bruker_so_path);
                    im_fac = &BrukerScan2InvIonMobilityConverterFactory::instance(bruker_so_path);
                    break;
                case ConversionMethod::OpenSource:
                    tof_fac = &OpenSourceTof2MzConverterFactory::instance();
                    im_fac = &OpenSourceScan2ImConverterFactory::instance();
                    break;
                case ConversionMethod::NoConversion:
                    tof_fac = &ErrorTof2MzConverterFactory::instance();
                    im_fac = &ErrorScan2InvIonMobilityConverterFactory::instance();
                    break;
            }
            return new TimsDataHandle(path, pcs, tof_fac, im_fac);
        }), py::arg("path"), py::arg("pcs") = pressure_compensation_strategy::NoPressureCompensation, py::arg("conversion_method") = ConversionMethod::Default)
        .def("no_peaks_total", &TimsDataHandle::no_peaks_total)
        .def("set_mz_lookup_frame", &TimsDataHandle::set_mz_lookup_frame)
        .def("set_inv_ion_mobility_lookup_frame", &TimsDataHandle::set_inv_ion_mobility_lookup_frame)
        .def("min_frame_id", &TimsDataHandle::min_frame_id)
        .def("max_frame_id", &TimsDataHandle::max_frame_id)
        .def("get_frame", &TimsDataHandle::get_frame, py::return_value_policy::reference_internal)
        .def("no_peaks_in_frames",
            [](TimsDataHandle& dh, const input_array<uint32_t>& frames)
            {
                return dh.no_peaks_in_frames(frames.data(), frames.size());
            })
        .def("no_peaks_in_slice", &TimsDataHandle::no_peaks_in_slice)
        .def("extract_frames",
            [](TimsDataHandle& dh, const input_array<uint32_t>& frames, py::buffer& result_b)
            {
                const size_t n = dh.no_peaks_in_frames(frames.data(), frames.size());
                dh.extract_frames(frames.data(),
                                  frames.size(),
                                  get_ptr<uint32_t>(result_b, "result", 4 * n, false, true));
            })
        .def("extract_frames",
            [](
                TimsDataHandle& dh,
                const input_array<uint32_t>& frames,
                py::buffer& frame_ids,
                py::buffer& scan_ids,
                py::buffer& tofs,
                py::buffer& intensities,
                py::buffer& mzs,
                py::buffer& inv_ion_mobilities,
                py::buffer& retention_times)
                {
                    const size_t n = dh.no_peaks_in_frames(frames.data(), frames.size());
                    dh.extract_frames(
                        frames.data(),
                        frames.size(),
                        get_ptr<uint32_t>(frame_ids, "frame", n),
                        get_ptr<uint32_t>(scan_ids, "scan", n),
                        get_ptr<uint32_t>(tofs, "tof", n),
                        get_ptr<uint32_t>(intensities, "intensity", n),
                        get_ptr<double>(mzs, "mz", n),
                        get_ptr<double>(inv_ion_mobilities, "inv_ion_mobility", n),
                        get_ptr<double>(retention_times, "retention_time", n)
                    );
                },
            py::arg("frames"),
            py::arg("frame"),
            py::arg("scan"),
            py::arg("tof"),
            py::arg("intensity"),
            py::arg("mz"),
            py::arg("inv_ion_mobility"),
            py::arg("retention_time")
        )
        .def("extract_frames_slice",
            [](TimsDataHandle& dh, size_t start, size_t end, size_t step, py::buffer& result_b)
            {
                const size_t n = dh.no_peaks_in_slice(start, end, step);
                dh.extract_frames_slice(start, end, step, get_ptr<uint32_t>(result_b, "result", 4 * n, false, true));
            })
        .def("extract_frames_slice",
            [](
            TimsDataHandle& dh,
            size_t start,
            size_t end,
            size_t step,
            py::buffer& frame_ids,
            py::buffer& scan_ids,
            py::buffer& tofs,
            py::buffer& intensities,
            py::buffer& mzs,
            py::buffer& inv_ion_mobilities,
            py::buffer& retention_times)
            {
            const size_t n = dh.no_peaks_in_slice(start, end, step);
            dh.extract_frames_slice(
                start,
                end,
                step,
                get_ptr<uint32_t>(frame_ids, "frame", n),
                get_ptr<uint32_t>(scan_ids, "scan", n),
                get_ptr<uint32_t>(tofs, "tof", n),
                get_ptr<uint32_t>(intensities, "intensity", n),
                get_ptr<double>(mzs, "mz", n),
                get_ptr<double>(inv_ion_mobilities, "inv_ion_mobility", n),
                get_ptr<double>(retention_times, "retention_time", n)
            );
        },
            py::arg("start"),
            py::arg("end"),
            py::arg("step"),
            py::arg("frame"),
            py::arg("scan"),
            py::arg("tof"),
            py::arg("intensity"),
            py::arg("mz"),
            py::arg("inv_ion_mobility"),
            py::arg("retention_time")
        )
        .def("sum_intensity_in_tof_ranges",
            [](
                TimsDataHandle& dh,
                const input_array<uint32_t>& frames,
                const input_array<int64_t>& tof_start,
                const input_array<int64_t>& tof_stop,
                uint64_t min_intensity)
            {
                if(frames.ndim() != 1)
                    throw py::value_error("frames must be one-dimensional");
                if(tof_start.ndim() != 2 || tof_stop.ndim() != 2)
                    throw py::value_error("tof_start and tof_stop must be two-dimensional: (regions, scans)");
                if(tof_start.shape(0) != tof_stop.shape(0) || tof_start.shape(1) != tof_stop.shape(1))
                    throw py::value_error("tof_start and tof_stop must have the same shape");
                const size_t n_frames = frames.shape(0);
                const size_t n_regions = tof_start.shape(0);
                const size_t n_scans = tof_start.shape(1);
                py::array_t<uint64_t> result({n_frames, n_regions, size_t(2)});
                uint64_t* out = result.mutable_data();
                {
                    py::gil_scoped_release release;
                    dh.sum_intensity_in_tof_ranges(frames.data(), n_frames,
                                                   tof_start.data(), tof_stop.data(),
                                                   n_regions, n_scans, min_intensity, out);
                }
                return result;
            },
            py::arg("frames"),
            py::arg("tof_start"),
            py::arg("tof_stop"),
            py::arg("min_intensity")
        )
        .def("extract_separate_frames", &extract_separate_frames)
        .def("per_frame_TIC",
            [](
                TimsDataHandle& dh,
                py::buffer& tics)
            {
                const size_t n = dh.get_frame_descs().empty() ? 0 : size_t(dh.max_frame_id()) - dh.min_frame_id() + 1;
                dh.per_frame_TIC(get_ptr<uint32_t>(tics, "tics", n, n == 0));
            }
        )
        .def("tof_to_mz",
                [](
                    TimsDataHandle& dh,
                    uint32_t frame_id,
                    const input_array<uint32_t>& arg
                )
                {
                    const size_t n = arg.size();
                    py::array_t<double> ret(n);
                    dh.tof2mz_converter->convert(frame_id, ret.mutable_data(), arg.data(), n);
                    return ret;
                }
        )
        .def("mz_to_tof",
                [](
                    TimsDataHandle& dh,
                    uint32_t frame_id,
                    const input_array<double>& arg
                )
                {
                    const size_t n = arg.size();
                    py::array_t<uint32_t> ret(n);
                    dh.tof2mz_converter->inverse_convert(frame_id, ret.mutable_data(), arg.data(), n);
                    return ret;
                }
        )
        .def("scan_to_inv_mobility",
                [](
                    TimsDataHandle& dh,
                    uint32_t frame_id,
                    const input_array<uint32_t>& arg
                )
                {
                    const size_t n = arg.size();
                    py::array_t<double> ret(n);
                    dh.scan2inv_ion_mobility_converter->convert(frame_id, ret.mutable_data(), arg.data(), n);
                    return ret;
                }
        )
        .def("inv_mobility_to_scan",
                [](
                    TimsDataHandle& dh,
                    uint32_t frame_id,
                    const input_array<double>& arg
                )
                {
                    const size_t n = arg.size();
                    py::array_t<uint32_t> ret(n);
                    dh.scan2inv_ion_mobility_converter->inverse_convert(frame_id, ret.mutable_data(), arg.data(), n);
                    return ret;
                }
        )
        ;

    // An uninitialised 1D array, like np.empty, but not from numpy's allocator,
    // how many of its bytes were marked for transparent huge pages, and how many
    // were populated with them: see huge_page_budgets() above. A reused mapping
    // takes neither budget.
    m.def("empty_array", [](size_t n, const py::dtype& dt, size_t hint_budget, size_t fill_budget)
                                {
                                    const size_t itemsize = static_cast<size_t>(dt.itemsize());
                                    if(itemsize != 0 && n > std::numeric_limits<size_t>::max() / itemsize)
                                        throw std::bad_alloc();
                                    const size_t nbytes = n * itemsize;
                                    const size_t threads = ThreadingManager::get_instance().get_no_opentims_threads();
                                    OutputBlock* block;
                                    size_t hinted = 0, filled = 0;
                                    {
                                        py::gil_scoped_release nogil;
                                        block = OutputBlock::allocate(nbytes);
                                        if(!block->reused)
                                        {
                                            hinted = hint_huge_pages(block->data, nbytes, hint_budget);
                                            // Marked memory is filled as far as it is marked; with
                                            // enabled=always (no hint budget), all memory may be. Only
                                            // for threaded extraction: one thread races with nobody, and
                                            // its faults cost a little less than filling separately.
                                            if(threads > 1)
                                                filled = populate_huge_pages(block->data, nbytes,
                                                                             hint_budget == 0 ? fill_budget : (std::min)(fill_budget, hinted),
                                                                             threads);
                                        }
                                    }
                                    py::capsule owner(block, &OutputBlock::release);
                                    return py::make_tuple(py::array(dt, {static_cast<py::ssize_t>(n)}, {static_cast<py::ssize_t>(itemsize)}, block->data, owner),
                                                          hinted, filled);
                                }, py::arg("n"), py::arg("dtype"), py::arg("hint_budget") = 0, py::arg("fill_budget") = 0);
    m.def("huge_page_budgets", []() { const auto b = huge_page_budgets(); return py::make_tuple(b.mark, b.fill); });
    m.def("huge_page_budgets_from", [](const std::string& enabled, const std::string& defrag, const std::string& buddyinfo,
                                       size_t page_size, size_t huge_size)
                                    {
                                        const auto b = huge_page_budgets_from(enabled, defrag, buddyinfo, page_size, huge_size);
                                        return py::make_tuple(b.mark, b.fill);
                                    }, py::arg("enabled"), py::arg("defrag"), py::arg("buddyinfo"),
          py::arg("page_size") = 4096, py::arg("huge_size") = size_t(2) << 20);
    // Unmap the kept mappings of dead output arrays (see MappingCache); returns the bytes they held.
    m.def("release_kept_memory", []()
                                {
#ifdef __linux__
                                    return MappingCache::instance().clear();
#else
                                    return size_t(0);
#endif
                                });
    m.def("huge_page_size", []() { return huge_page_size(); });

    m.def("setup_bruker_so", [](const std::string& path)
                                {
                                    setup_bruker(path);
                                    bruker_so_path = path;
                                    bruker_so_initialized = true;
                                });
    m.def("setup_opensource", []()
                                {
                                    setup_opensource();
                                });
    m.def("set_num_threads", [](size_t n)
                                {
                                    ThreadingManager::get_instance().set_num_threads(n);
                                });
    m.def("simd_level", []()
                                {
                                    const opentims_simd::DecodeKernels& k = opentims_simd::decode_kernels();
                                    return py::make_tuple(std::string(opentims_simd::simd_level_name(opentims_simd::current_simd_level())),
                                                          std::string(k.name), k.lanes);
                                });
    m.def("simd_levels_available", []()
                                {
                                    std::vector<std::string> names;
                                    for(int l = 0; l < opentims_simd::SIMD_LEVEL_COUNT; l++)
                                        if(opentims_simd::simd_level_available(static_cast<opentims_simd::SimdLevel>(l)))
                                            names.emplace_back(opentims_simd::simd_level_name(static_cast<opentims_simd::SimdLevel>(l)));
                                    return names;
                                });
    m.def("set_simd_level", [](const std::string& name)
                                {
                                    return opentims_simd::set_simd_level(opentims_simd::simd_level_from_name(name.c_str()));
                                });
    m.def("setup_sqlite_so", []([[maybe_unused]] const std::string& path)
                                {
#ifndef OPENTIMS_LINK_SQLITE_STATICALLY
                                    ot_sqlite::sqlite_so_handle.emplace(path);
#endif
                                });
}
