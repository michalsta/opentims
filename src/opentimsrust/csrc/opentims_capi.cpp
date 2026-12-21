/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

// A C ABI over the C++ core, for the Rust bindings (opentimsrust).
//
// No exception crosses this boundary: every entry point that can fail takes a
// `char** err`, and on failure returns a failure value and stores there a
// message allocated with malloc, which the caller frees with ot_free_error().
// On success *err is left untouched.

#include <cstdlib>
#include <cstring>
#include <memory>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>

#include "opentims_all.h"

extern "C" {

typedef struct OtHandle OtHandle;
typedef struct OtWorkspace OtWorkspace;

typedef struct OtFrameInfo
{
    uint32_t id;
    uint32_t num_scans;
    uint32_t num_peaks;
    uint32_t msms_type;
    double intensity_correction;
    double time;
} OtFrameInfo;

// Called once per peak by ot_for_each_peak(); a nonzero return stops the walk.
typedef int (*ot_peak_visitor)(void* ctx, uint32_t scan, uint32_t tof, uint32_t intensity);

enum OtConversion
{
    OT_CONVERSION_DEFAULT = 0,
    OT_CONVERSION_BRUKER = 1,
    OT_CONVERSION_OPENSOURCE = 2,
    OT_CONVERSION_NONE = 3
};

} // extern "C"

namespace {

std::mutex setup_mutex;
bool setup_done = false;          // setup_bruker() or setup_opensource() was called
std::string bruker_so_path;       // non-empty once setup_bruker() succeeded

// The core's global converter default is "no conversion": like opentimspy, fall
// back to the open-source converters unless the user chose otherwise first.
void ensure_default_setup()
{
    std::lock_guard<std::mutex> lock(setup_mutex);
    if(!setup_done)
    {
        setup_opensource();
        setup_done = true;
    }
}

void set_error(char** err, const char* msg)
{
    if(err == nullptr)
        return;
    const size_t len = std::strlen(msg);
    char* copy = static_cast<char*>(std::malloc(len + 1));
    if(copy != nullptr)
        std::memcpy(copy, msg, len + 1);
    *err = copy; // a null message still signals the failure through the return value
}

// Runs f(); converts any exception into an error message and returns fail_value.
template<typename R, typename F>
R guarded(char** err, R fail_value, F&& f)
{
    try
    {
        return f();
    }
    catch(const std::bad_alloc&)
    {
        set_error(err, "out of memory");
    }
    catch(const std::exception& e)
    {
        set_error(err, e.what());
    }
    catch(...)
    {
        set_error(err, "unknown C++ exception");
    }
    return fail_value;
}

TimsDataHandle& H(OtHandle* h) { return *reinterpret_cast<TimsDataHandle*>(h); }

// Scratch for decoding on the caller's thread: a decompression buffer, grown to the
// largest frame decoded so far, and a zstd context. Used by one thread at a time.
struct Workspace
{
    std::unique_ptr<char[]> buffer;
    size_t capacity = 0;
    std::unique_ptr<ZSTD_DCtx, size_t(*)(ZSTD_DCtx*)> ctx{nullptr, &ZSTD_freeDCtx};

    char* buffer_for(const TimsFrame& frame)
    {
        const size_t needed = frame.data_size_bytes();
        if(needed > capacity)
        {
            buffer.reset(new char[needed]);  // not zeroed: decompression writes it
            capacity = needed;
        }
        return buffer.get();
    }
};

Workspace& W(OtWorkspace* w) { return *reinterpret_cast<Workspace*>(w); }

// The frame with the given id, or an error naming it.
const TimsFrame& frame_or_throw(OtHandle* h, uint32_t id)
{
    auto& descs = H(h).get_frame_descs();
    auto it = descs.find(id);
    if(it == descs.end())
        throw std::out_of_range("no frame with id " + std::to_string(id) + " in the dataset");
    return it->second;
}

// Visits every peak of one frame; returns 1 when all peaks were visited, 2 when the
// visitor stopped the walk.
int walk_peaks(const TimsFrame& frame, ot_peak_visitor visit, void* ctx, char* buffer, ZSTD_DCtx* zctx)
{
    struct Stop {};
    try
    {
        frame.for_each_peak([&](uint32_t scan, uint32_t tof, uint32_t intensity) {
            if(visit(ctx, scan, tof, intensity) != 0)
                throw Stop{};
        }, buffer, zctx);
    }
    catch(const Stop&)
    {
        return 2;
    }
    return 1;
}

// The converters take uint32_t sizes.
constexpr size_t CHUNK = size_t(1) << 30;

} // namespace

extern "C" {

void ot_free_error(char* err)
{
    std::free(err);
}

int ot_setup_opensource(char** err)
{
    return guarded(err, 0, [&] {
        std::lock_guard<std::mutex> lock(setup_mutex);
        setup_opensource();
        setup_done = true;
        return 1;
    });
}

int ot_setup_bruker(const char* path, char** err)
{
    return guarded(err, 0, [&] {
        std::lock_guard<std::mutex> lock(setup_mutex);
        setup_bruker(path);
        bruker_so_path = path;
        setup_done = true;
        return 1;
    });
}

int ot_bruker_initialized()
{
    std::lock_guard<std::mutex> lock(setup_mutex);
    return bruker_so_path.empty() ? 0 : 1;
}

int ot_set_num_threads(size_t n, char** err)
{
    return guarded(err, 0, [&] {
        ThreadingManager::get_instance().set_num_threads(n);
        return 1;
    });
}

OtHandle* ot_open(const char* path, int pcs, int conversion, char** err)
{
    return guarded(err, static_cast<OtHandle*>(nullptr), [&] {
        if(pcs < 0 || pcs > 3)
            throw std::invalid_argument("invalid pressure compensation strategy");
        Tof2MzConverterFactory* tof_fac = nullptr;
        Scan2InvIonMobilityConverterFactory* im_fac = nullptr;
        switch(conversion)
        {
            case OT_CONVERSION_DEFAULT:
                ensure_default_setup();
                break;
            case OT_CONVERSION_BRUKER:
            {
                std::string so_path;
                {
                    std::lock_guard<std::mutex> lock(setup_mutex);
                    so_path = bruker_so_path;
                }
                if(so_path.empty())
                    throw std::runtime_error("Bruker conversion requested, but the Bruker library has not been set up (call setup_bruker first)");
                tof_fac = &BrukerTof2MzConverterFactory::instance(so_path);
                im_fac = &BrukerScan2InvIonMobilityConverterFactory::instance(so_path);
                break;
            }
            case OT_CONVERSION_OPENSOURCE:
                tof_fac = &OpenSourceTof2MzConverterFactory::instance();
                im_fac = &OpenSourceScan2ImConverterFactory::instance();
                break;
            case OT_CONVERSION_NONE:
                tof_fac = &ErrorTof2MzConverterFactory::instance();
                im_fac = &ErrorScan2InvIonMobilityConverterFactory::instance();
                break;
            default:
                throw std::invalid_argument("invalid conversion method");
        }
        auto* dh = new TimsDataHandle(path, static_cast<pressure_compensation_strategy>(pcs), tof_fac, im_fac);
        return reinterpret_cast<OtHandle*>(dh);
    });
}

void ot_close(OtHandle* h)
{
    delete reinterpret_cast<TimsDataHandle*>(h);
}

uint32_t ot_min_frame_id(OtHandle* h) { return H(h).min_frame_id(); }
uint32_t ot_max_frame_id(OtHandle* h) { return H(h).max_frame_id(); }
int ot_has_frame(OtHandle* h, uint32_t id) { return H(h).has_frame(id) ? 1 : 0; }
size_t ot_no_frames(OtHandle* h) { return H(h).get_frame_descs().size(); }
size_t ot_no_peaks_total(OtHandle* h) { return H(h).no_peaks_total(); }
size_t ot_max_peaks_in_frame(OtHandle* h) { return H(h).max_peaks_in_frame(); }

// Fills out[0 .. ot_no_frames()) with the frame descriptions, sorted by id.
void ot_frame_infos(OtHandle* h, OtFrameInfo* out)
{
    size_t ii = 0;
    for(const auto& kv : H(h).get_frame_descs())
    {
        const TimsFrame& f = kv.second;
        out[ii++] = OtFrameInfo{f.id, f.num_scans, f.num_peaks, f.msms_type, f.intensity_correction, f.time};
    }
    std::sort(out, out + ii, [](const OtFrameInfo& a, const OtFrameInfo& b) { return a.id < b.id; });
}

int ot_frame_info(OtHandle* h, uint32_t id, OtFrameInfo* out)
{
    auto& descs = H(h).get_frame_descs();
    auto it = descs.find(id);
    if(it == descs.end())
        return 0;
    const TimsFrame& f = it->second;
    *out = OtFrameInfo{f.id, f.num_scans, f.num_peaks, f.msms_type, f.intensity_correction, f.time};
    return 1;
}

// Returns SIZE_MAX on failure (a frame id absent from the dataset).
size_t ot_no_peaks_in_frames(OtHandle* h, const uint32_t* ids, size_t n, char** err)
{
    return guarded(err, SIZE_MAX, [&] { return H(h).no_peaks_in_frames(ids, n); });
}

size_t ot_no_peaks_in_slice(OtHandle* h, uint32_t start, uint32_t end, uint32_t step, char** err)
{
    return guarded(err, SIZE_MAX, [&] { return H(h).no_peaks_in_slice(start, end, step); });
}

// Each non-null column must hold ot_no_peaks_in_frames(ids) values. intensities are
// corrected to a 100 ms accumulation time, raw_intensities are as stored.
int ot_extract_frames(OtHandle* h, const uint32_t* ids, size_t n,
                      uint32_t* frame_ids, uint32_t* scan_ids, uint32_t* tofs, uint32_t* intensities,
                      double* mzs, double* inv_ion_mobilities, double* retention_times,
                      uint32_t* raw_intensities, char** err)
{
    return guarded(err, 0, [&] {
        H(h).extract_frames(ids, n, PeakColumns{frame_ids, scan_ids, tofs, intensities, mzs, inv_ion_mobilities,
                                                retention_times, raw_intensities});
        return 1;
    });
}

// Each column must hold max_frame_id - min_frame_id + 1 values (none if no frames).
int ot_per_frame_tic(OtHandle* h, uint32_t* out, char** err)
{
    return guarded(err, 0, [&] {
        H(h).per_frame_TIC(out);
        return 1;
    });
}

int ot_sum_intensity_in_tof_ranges(OtHandle* h, const uint32_t* frame_ids, size_t n_frames,
                                   const int64_t* tof_start, const int64_t* tof_stop,
                                   size_t n_regions, size_t n_scans, uint64_t min_intensity,
                                   uint64_t* result, char** err)
{
    return guarded(err, 0, [&] {
        H(h).sum_intensity_in_tof_ranges(frame_ids, n_frames, tof_start, tof_stop,
                                         n_regions, n_scans, min_intensity, result);
        return 1;
    });
}

int ot_tof_to_mz(OtHandle* h, uint32_t frame_id, const uint32_t* tofs, double* mzs, size_t n, char** err)
{
    return guarded(err, 0, [&] {
        for(size_t off = 0; off < n; off += CHUNK)
            H(h).tof2mz_converter->convert(frame_id, mzs + off, tofs + off, static_cast<uint32_t>(std::min(CHUNK, n - off)));
        return 1;
    });
}

int ot_mz_to_tof(OtHandle* h, uint32_t frame_id, const double* mzs, uint32_t* tofs, size_t n, char** err)
{
    return guarded(err, 0, [&] {
        for(size_t off = 0; off < n; off += CHUNK)
            H(h).tof2mz_converter->inverse_convert(frame_id, tofs + off, mzs + off, static_cast<uint32_t>(std::min(CHUNK, n - off)));
        return 1;
    });
}

int ot_scan_to_inv_mobility(OtHandle* h, uint32_t frame_id, const uint32_t* scans, double* out, size_t n, char** err)
{
    return guarded(err, 0, [&] {
        for(size_t off = 0; off < n; off += CHUNK)
            H(h).scan2inv_ion_mobility_converter->convert(frame_id, out + off, scans + off, static_cast<uint32_t>(std::min(CHUNK, n - off)));
        return 1;
    });
}

int ot_inv_mobility_to_scan(OtHandle* h, uint32_t frame_id, const double* ims, uint32_t* scans, size_t n, char** err)
{
    return guarded(err, 0, [&] {
        for(size_t off = 0; off < n; off += CHUNK)
            H(h).scan2inv_ion_mobility_converter->inverse_convert(frame_id, scans + off, ims + off, static_cast<uint32_t>(std::min(CHUNK, n - off)));
        return 1;
    });
}

// has_frame == 0 returns to exact conversion.
int ot_set_mz_lookup_frame(OtHandle* h, int has_frame, uint32_t frame, char** err)
{
    return guarded(err, 0, [&] {
        H(h).set_mz_lookup_frame(has_frame ? std::optional<uint32_t>(frame) : std::nullopt);
        return 1;
    });
}

int ot_set_inv_ion_mobility_lookup_frame(OtHandle* h, int has_frame, uint32_t frame, char** err)
{
    return guarded(err, 0, [&] {
        H(h).set_inv_ion_mobility_lookup_frame(has_frame ? std::optional<uint32_t>(frame) : std::nullopt);
        return 1;
    });
}

// Visits every peak of one frame, in storage order. Returns 1 when all peaks were
// visited, 2 when the visitor stopped the walk, 0 on error.
int ot_for_each_peak(OtHandle* h, uint32_t frame_id, ot_peak_visitor visit, void* ctx, char** err)
{
    return guarded(err, 0, [&] {
        return walk_peaks(H(h).get_frame(frame_id), visit, ctx, nullptr, nullptr);
    });
}

OtWorkspace* ot_workspace_new(char** err)
{
    return guarded(err, static_cast<OtWorkspace*>(nullptr), [&] {
        auto w = std::make_unique<Workspace>();
        w->ctx.reset(ZSTD_createDCtx());
        if(!w->ctx)
            throw std::bad_alloc();
        return reinterpret_cast<OtWorkspace*>(w.release());
    });
}

void ot_workspace_free(OtWorkspace* w)
{
    delete reinterpret_cast<Workspace*>(w);
}

// As ot_extract_frames(), decoding the frames one after another on the calling thread
// with the workspace's scratch: nothing of the handle's is written, so other threads
// may use the handle meanwhile (each with its own workspace).
int ot_extract_frames_ws(OtHandle* h, OtWorkspace* ws, const uint32_t* ids, size_t n,
                         uint32_t* frame_ids, uint32_t* scan_ids, uint32_t* tofs, uint32_t* intensities,
                         double* mzs, double* inv_ion_mobilities, double* retention_times,
                         uint32_t* raw_intensities, char** err)
{
    return guarded(err, 0, [&] {
        Workspace& w = W(ws);
        auto at = [](auto* column, size_t offset) { return column == nullptr ? nullptr : column + offset; };
        size_t offset = 0;
        for(size_t ii = 0; ii < n; ii++)
        {
            const TimsFrame& frame = frame_or_throw(h, ids[ii]);
            if(frame.num_peaks == 0)
                continue;
            frame.save_to_buffs(PeakColumns{at(frame_ids, offset), at(scan_ids, offset), at(tofs, offset),
                                            at(intensities, offset), at(mzs, offset), at(inv_ion_mobilities, offset),
                                            at(retention_times, offset), at(raw_intensities, offset)},
                                w.buffer_for(frame), w.ctx.get());
            offset += frame.num_peaks;
        }
        return 1;
    });
}

// As ot_for_each_peak(), with the workspace's scratch instead of a buffer and a zstd
// context allocated for the call.
int ot_for_each_peak_ws(OtHandle* h, OtWorkspace* ws, uint32_t frame_id, ot_peak_visitor visit, void* ctx, char** err)
{
    return guarded(err, 0, [&] {
        const TimsFrame& frame = frame_or_throw(h, frame_id);
        Workspace& w = W(ws);
        return walk_peaks(frame, visit, ctx, frame.num_peaks == 0 ? nullptr : w.buffer_for(frame), w.ctx.get());
    });
}

} // extern "C"
