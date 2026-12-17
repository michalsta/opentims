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
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <new>
#include <sstream>
#include <string>
#include "platform.h"
#ifdef __linux__
#include <sys/mman.h>
#include <unistd.h>
#endif
#include "opentims_all.h"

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
// free huge pages reach (huge_page_budget), so that the mark never has to
// compact; and only with 4 KiB base pages, where huge pages pay: with 2 MiB pages
// random access to the arrays afterwards (fancy indexing, argsort) ran 1.25-1.5x
// faster on x86-64, while with 16 KiB pages (Apple M1 under Asahi, 32 MiB huge
// pages) filling them took twice as long and random access gained 10% at most.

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

static size_t base_page_size()
{
#ifdef __linux__
    const long v = sysconf(_SC_PAGESIZE);
    return v > 0 ? static_cast<size_t>(v) : 4096;
#else
    return 4096;
#endif
}

// Memory for an output array. Blocks of 4 MiB or more are mappings of their
// own, so that neither numpy's nor malloc's huge page mark reaches them, and so
// that a mark of ours never outlives the array (on the malloc heap it would stay
// with memory that later allocations reuse). Blocks of two huge pages or more
// are aligned to a huge page, so that all of them may be backed by huge pages.
struct OutputBlock
{
    void* data;
    size_t mapped; // 0: from std::malloc

    static OutputBlock* allocate(size_t nbytes)
    {
#ifdef __linux__
        const size_t hp = huge_page_size();
        const size_t page = base_page_size();
        if(nbytes >= (size_t(4) << 20) && nbytes <= std::numeric_limits<size_t>::max() - 2 * hp)
        {
            const size_t align = nbytes >= 2 * hp ? hp : page;
            const size_t len = (nbytes + align - 1) & ~(align - 1);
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
            return new OutputBlock{reinterpret_cast<void*>(aligned), len};
        }
#endif
        void* p = std::malloc((std::max)(nbytes, size_t(1)));
        if(p == nullptr)
            throw std::bad_alloc();
        return new OutputBlock{p, 0};
    }

    static void release(void* block)
    {
        OutputBlock* b = static_cast<OutputBlock*>(block);
#ifdef __linux__
        if(b->mapped != 0)
            munmap(b->data, b->mapped);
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

// How many bytes of fresh memory may be marked MADV_HUGEPAGE without making
// page faults compact or reclaim memory, from the contents of
// /sys/kernel/mm/transparent_hugepage/{enabled,defrag} and /proc/buddyinfo.
static size_t huge_page_budget_from(const std::string& enabled, const std::string& defrag, const std::string& buddyinfo,
                                    size_t page_size, size_t huge_size)
{
    if(page_size == 0 || huge_size < page_size || (page_size & (page_size - 1)) != 0 || (huge_size & (huge_size - 1)) != 0)
        return 0;
    // Only with 4 KiB base pages: see the top of this section.
    if(page_size != 4096)
        return 0;
    // The buddy order of one huge page: 9 for 2 MiB over 4 KiB pages.
    int huge_order = 0;
    while((page_size << huge_order) < huge_size)
        huge_order++;
    // always: unmarked memory gets huge pages anyway, and marking it would let
    // faults compact (defrag=madvise). never, or unknown: the mark does nothing.
    if(selected_choice(enabled) != "madvise")
        return 0;
    const std::string mode = selected_choice(defrag);
    if(mode == "defer" || mode == "never")
        return std::numeric_limits<size_t>::max(); // faults never compact here
    if(mode != "madvise" && mode != "defer+madvise" && mode != "always")
        return 0;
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

static size_t huge_page_budget()
{
#ifdef __linux__
    auto slurp = [](const char* path) {
        std::ifstream f(path);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };
    return huge_page_budget_from(slurp("/sys/kernel/mm/transparent_hugepage/enabled"),
                                 slurp("/sys/kernel/mm/transparent_hugepage/defrag"),
                                 slurp("/proc/buddyinfo"),
                                 base_page_size(), huge_page_size());
#else
    return 0;
#endif
}

// Mark the whole huge-page-sized stretches of [data, data + nbytes), from the start and
// up to budget bytes, MADV_HUGEPAGE. Returns the number of bytes marked.
static size_t hint_huge_pages([[maybe_unused]] void* data, [[maybe_unused]] size_t nbytes, [[maybe_unused]] size_t budget)
{
#ifdef __linux__
    const size_t hp = huge_page_size();
    const uintptr_t begin = (reinterpret_cast<uintptr_t>(data) + hp - 1) & ~(hp - 1);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(data) + nbytes) & ~(hp - 1);
    if(end <= begin)
        return 0;
    const size_t len = (std::min)(size_t(end - begin), budget & ~(hp - 1));
    if(len == 0 || madvise(reinterpret_cast<void*>(begin), len, MADV_HUGEPAGE) != 0)
        return 0;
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
    // and how many of its bytes were marked for transparent huge pages:
    // see huge_page_budget() above.
    m.def("empty_array", [](size_t n, const py::dtype& dt, size_t hint_budget)
                                {
                                    const size_t itemsize = static_cast<size_t>(dt.itemsize());
                                    if(itemsize != 0 && n > std::numeric_limits<size_t>::max() / itemsize)
                                        throw std::bad_alloc();
                                    const size_t nbytes = n * itemsize;
                                    OutputBlock* block = OutputBlock::allocate(nbytes);
                                    py::capsule owner(block, &OutputBlock::release);
                                    void* data = block->data;
                                    const size_t hinted = hint_huge_pages(data, nbytes, hint_budget);
                                    return py::make_tuple(py::array(dt, {static_cast<py::ssize_t>(n)}, {static_cast<py::ssize_t>(itemsize)}, data, owner), hinted);
                                }, py::arg("n"), py::arg("dtype"), py::arg("hint_budget") = 0);
    m.def("huge_page_budget", []() { return huge_page_budget(); });
    m.def("huge_page_budget_from", &huge_page_budget_from, py::arg("enabled"), py::arg("defrag"), py::arg("buddyinfo"),
          py::arg("page_size") = 4096, py::arg("huge_size") = size_t(2) << 20);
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
    m.def("setup_sqlite_so", []([[maybe_unused]] const std::string& path)
                                {
#ifndef OPENTIMS_LINK_SQLITE_STATICALLY
                                    ot_sqlite::sqlite_so_handle.emplace(path);
#endif
                                });
}
