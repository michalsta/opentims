/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

#pragma once
#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <unordered_map>
#include <limits>
#include <stdexcept>
#include <cmath>
#include <functional>

#include "platform.h"
#include "simd_kernels.h"

// For the templates that call a visitor per peak: inlined into the caller, the
// visitor's by-reference captures (counters, sums) stay in registers; called
// out of line, every store through an output pointer might alias them, and
// each peak waits on a load and a store of the counter.
#if defined(_MSC_VER) && !defined(__clang__)
#define OPENTIMS_FORCE_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define OPENTIMS_FORCE_INLINE inline __attribute__((always_inline))
#else
#define OPENTIMS_FORCE_INLINE inline
#endif
#include "bruker_api.h"

#ifdef OPENTIMS_BUILDING_R
#include <zstd.h>
#else
#include "zstd/zstd.h"
#endif


#ifdef OPENTIMS_BUILDING_R
#define STRICT_R_HEADERS
#include "mio.h"
#include <Rcpp.h>
#else
#include "mio.hpp"
#endif



class TimsDataHandle;

//! Output columns for extracted peaks; nullptr for a column not wanted.
/**
 * One value per peak in each column present. intensities are corrected to a 100 ms
 * accumulation time (raw * 100 / AccumulationTime, rounded), as everywhere in
 * OpenTIMS; raw_intensities are the detector counts as stored in the file. Either,
 * both or neither may be requested.
 */
struct PeakColumns
{
    uint32_t* frame_ids = nullptr;
    uint32_t* scan_ids = nullptr;
    uint32_t* tofs = nullptr;
    uint32_t* intensities = nullptr;
    double* mzs = nullptr;
    double* inv_ion_mobilities = nullptr;
    double* retention_times = nullptr;
    uint32_t* raw_intensities = nullptr;   // last: brace-initialisation by position stays valid
};

int tims_sql_callback(void* out, int cols, char** row, char** colnames);

class TimsFrame
{
    // A decompressed frame: its uint32 words stored as four byte planes.
    struct DecompressedView
    {
        const char* bytes0 = nullptr;
        const char* bytes1 = nullptr;
        const char* bytes2 = nullptr;
        const char* bytes3 = nullptr;

        inline uint32_t operator[](size_t index) const
        {
            uint32_t ret;
            char* bytes = reinterpret_cast<char*>(&ret);

            bytes[0] = bytes0[index];
            bytes[1] = bytes1[index];
            bytes[2] = bytes2[index];
            bytes[3] = bytes3[index];

            return ret;
        }
    };

    // Set by decompress(), cleared by close(). Only the explicit caching API
    // touches these; extraction decodes into caller-provided or temporary
    // buffers, so it never modifies the frame.
    std::unique_ptr<char[]> back_buffer;
    DecompressedView cached;

    DecompressedView decompress_into(char* decompression_buffer, ZSTD_DCtx* decomp_ctx) const;

    // The AccumulationTime correction, as every extraction applies it. Clamped before
    // conversion: a double out of uint32's range converts with undefined behaviour.
    // Only nonsensical AccumulationTime values (zero, negative, tiny) get there; the
    // clamp also turns NaN (0 * inf) into 0.
    // Runs once per peak, so how it compiles matters. On x86, std::fmax and std::fmin
    // are libm calls under GCC (maxsd/minsd treat NaN differently), while these
    // comparisons are single instructions. Elsewhere it is the other way round:
    // AArch64 has fmaxnm/fminnm, and the comparisons block vectorisation.
    static inline uint32_t correct_intensity(uint32_t raw, double correction)
    {
        // Exact: every uint32 is representable as a double.
        constexpr double uint32_max = static_cast<double>((std::numeric_limits<uint32_t>::max)());
        // Unfused, as the kernels: the same bits on every platform.
        double x = opentims_simd::mul_unfused(static_cast<double>(raw), correction) + 0.5;
#ifdef OPENTIMS_X86
        x = x > 0.0 ? x : 0.0;
        x = x < uint32_max ? x : uint32_max;
#else
        x = std::fmin(std::fmax(x, 0.0), uint32_max);
#endif
        return static_cast<uint32_t>(x);
    }

    // Where decode_run() has got to in a frame: the next peak, and its scan.
    struct PeakCursor
    {
        uint32_t peak = 0;         // peaks decoded so far
        uint32_t assigned = 0;     // peaks given to scans [0, scan] so far
        uint32_t scan = 0;         // the scan of the next peak, once left > 0
        uint32_t left = 0;         // peaks of that scan still to decode
        uint32_t accum_tof = 0;    // its TOF sum so far
        bool started = false;
    };

    // Decodes the next n peaks of a decompressed frame into scan_ids (may be
    // null), tofs, intensities (corrected) and raw_intensities (as stored), and
    // advances the cursor. At least one of the two intensity columns must be
    // given; scan_ids, intensities or raw_intensities may be null. The only
    // code that knows the decompressed layout:
    // first num_scans words are scan headers; header s+1 holds twice the number
    // of peaks in scan s (header 0 and the last scan's count are implicit). Peak
    // data follows: interleaved TOF deltas and intensities, 2 words per peak.
    // Each word is stored as four byte planes (data.bytes0..3).
    // The scans a run of decode_run() covered: count runs of lengths[r] peaks
    // in scan scans[r], in order. Room for n entries is enough.
    struct ScanRuns
    {
        uint32_t* scans;
        uint32_t* lengths;
        uint32_t count;
    };

    void decode_run(const DecompressedView& data, PeakCursor& cursor,
                    uint32_t* scan_ids, uint32_t* tofs, uint32_t* intensities, uint32_t n,
                    ScanRuns* runs = nullptr, uint32_t* raw_intensities = nullptr) const;

    // Calls visit(scan_id, tof, corrected_intensity) for every peak of a decompressed
    // frame, in storage order.
    template<typename Visitor>
    OPENTIMS_FORCE_INLINE void walk(const DecompressedView& data, Visitor&& visit) const;

    [[noreturn]] void throw_corrupted(const char* what) const;

    // Writes the requested columns (null pointers are skipped). `stream`: with
    // stores that bypass the caches, for outputs far larger than them.
    void decode(const DecompressedView& data, const PeakColumns& out, bool stream = false) const;
    void decode_fused(const DecompressedView& data, const PeakColumns& out, bool stream) const;
    void decode_by_columns(const DecompressedView& data, PeakColumns out) const;

    const uint64_t tims_bin_offset; ///< Byte offset of the compressed frame within analysis.tdf_bin

    friend class TimsDataHandle;
    friend int tims_sql_callback(void* out, int cols, char** row, char** colnames);

    TimsDataHandle& parent_tdh;

    /* TODO: implement the below one day.
    template void save_to_buffs_impl<bool frame_ids_present,
                                     bool scan_ids_present,
                                     bool intensities_present,
                                     bool mzs_present,
                                     bool inv_ion_mobilities_present,
                                     bool retention_times_present,
                                     > (uint32_t* frame_ids,
                                        uint32_t* scan_ids,
                                        uint32_t* tofs,
                                        uint32_t* intensities,
                                        double* mzs,
                                        double* inv_ion_mobilities,
                                        double* retention_times,
                                        ZSTD_DCtx* decomp_ctx = nullptr);
    */

    TimsFrame(uint32_t _id,
              uint32_t _num_scans,
              uint32_t _num_peaks,
              uint32_t _msms_type,
              double _intensity_correction,
              double _time,
              uint64_t _tims_bin_offset,
              TimsDataHandle& parent_hndl
            );

    static TimsFrame TimsFrameFromSql(char** sql_row,
                                      TimsDataHandle& parent_handle);

    inline size_t data_size_ints() const
    {
        const uint64_t words = uint64_t(num_scans) + 2 * uint64_t(num_peaks);
        // Reject sizes outside the supported 32-bit word-count range before
        // allocating, and ensure the byte count fits on narrower platforms.
        if(words > (std::numeric_limits<uint32_t>::max)() ||
           words > (std::numeric_limits<size_t>::max)() / 4)
            throw std::runtime_error("Frame " + std::to_string(id) + ": decompressed size exceeds the supported range");
        return static_cast<size_t>(words);
    }


public:

    const uint32_t id;          ///< ID of the frame
    const uint32_t num_scans;   ///< Number of scans this frame contains
    const uint32_t num_peaks;   ///< Number of peaks this frame contains (summed across all scans)
    const uint32_t msms_type;   ///< The MS/MS type of this frame
    const double intensity_correction;
    const double time;

     //! \brief Prints out to stdout a short summary of this frame.
    void print() const;

    //! Return the size of back buffer needed to store raw TIMS data.
    inline size_t data_size_bytes() const { return data_size_ints() * 4; };

    //! Precalculates and memorizes all the information contained within this frame.
    /**
     * This method extracts all the data associated with the frame and stores it in memory.
     * Without it, the data (mz values, intensities, etc.) will be re-calculated every time they
     * are accessed. After this method is called, they will be just retrieved from RAM.
     *
     * This is a purely performance-enchancing method - it is recommended to call it if
     * repeated access to the frame is necessary, before the access, and to call close()
     * afterward.
     *
     * @param decompression_buffer optional, a pre-allocated buffer which will be used for
     *        the decompression; it must stay valid until close(), and must be at least
     *        data_size_bytes() large. If null, the frame allocates a buffer of its own.
     * @param decomp_ctx optional, a zstd decompression context. If null, the context of
     *        the parent handle will be used, making this non-thread-safe.
     */
    void decompress(char* decompression_buffer = nullptr, ZSTD_DCtx* decomp_ctx = nullptr);

    //! Releases the storage taken by decompress() method, without destroying the frame. Will be called in destructor.
    void close();

    //! Retrieve the MS peak data held by the frame.
    /**
     * The data is saved to the passed buffers - if some of this data is unnecessary, then nullptr
     * may be passed as the corresponding pointer.
     * The buffers are passed and returned by columns. Each row corresponds to one MS peak.
     * Each buffer must be albe to hold at least this->num_peaks values.
     *
     * Uses the data cached by decompress() if present. Otherwise decompresses into the
     * parent handle's shared buffer (and its context, unless decomp_ctx is given), so it
     * must not run concurrently with other extractions from the same handle; use the
     * overload taking a decompression buffer for that.
     *
     * @param frame_ids     The repeated ID of this frame.
     * @param scan_ids      IDs of the scan a peak comes from.
     * @param tofs          Times of Flight of peaks.
     * @param intensities   Signal intensities of peaks.
     * @param mzs           M/Z ratios of peaks.
     * @param inv_ion_mobilities    Inverse ion mobilities (in seconds).
     * @param retention_times       Retention times (in seconds).
     */
    void save_to_buffs(uint32_t* frame_ids,
                       uint32_t* scan_ids,
                       uint32_t* tofs,
                       uint32_t* intensities,
                       double* mzs,
                       double* inv_ion_mobilities,
                       double* retention_times,
                       ZSTD_DCtx* decomp_ctx = nullptr);

    //! Retrieve the MS peak data held by the frame; thread-safe.
    /**
     * As above, but never modifies the frame and uses no state shared through the parent
     * handle, so it may run concurrently for any frames, including the same frame.
     * The data cached by decompress() is not used. Computing mzs or inv_ion_mobilities is
     * only as thread-safe as the handle's converters.
     *
     * @param decompression_buffer  Buffer of at least data_size_bytes(); if null, one is
     *                              allocated for the call.
     * @param decomp_ctx            zstd context owned by the calling thread; if null, one
     *                              is created for the call.
     */
    void save_to_buffs(uint32_t* frame_ids,
                       uint32_t* scan_ids,
                       uint32_t* tofs,
                       uint32_t* intensities,
                       double* mzs,
                       double* inv_ion_mobilities,
                       double* retention_times,
                       char* decompression_buffer,
                       ZSTD_DCtx* decomp_ctx) const;

    //! Retrieve the MS peak data held by the frame into the given columns; thread-safe.
    /**
     * As the overload above, with the columns in a PeakColumns: the only way to get
     * raw_intensities. Each column present must hold num_peaks values.
     */
    void save_to_buffs(const PeakColumns& columns,
                       char* decompression_buffer,
                       ZSTD_DCtx* decomp_ctx) const;

    //! Visit every peak of the frame without storing it anywhere; thread-safe.
    /**
     * Calls visit(scan_id, tof, intensity) once per peak, in the order the frame stores
     * them: scan by scan, by increasing scan id. The values are exactly those
     * save_to_buffs() extracts, intensities included (corrected for AccumulationTime).
     *
     * Meant for reductions over many peaks - sums, histograms, filters - where writing
     * every peak to memory first costs more than the reduction itself.
     *
     * Thread-safe on the same terms as the save_to_buffs() overload taking a
     * decompression buffer: it never modifies the frame and uses no state shared
     * through the parent handle. The data cached by decompress() is not used.
     *
     * @param visit                 Callable as visit(uint32_t scan_id, uint32_t tof, uint32_t intensity).
     * @param decompression_buffer  Buffer of at least data_size_bytes(); if null, one is
     *                              allocated for the call.
     * @param decomp_ctx            zstd context owned by the calling thread; if null, one
     *                              is created for the call.
     */
    template<typename Visitor>
    OPENTIMS_FORCE_INLINE void for_each_peak(Visitor&& visit,
                       char* decompression_buffer = nullptr,
                       ZSTD_DCtx* decomp_ctx = nullptr) const;

    //! This function is deprecated and intentionally undocumented; do not use.
    void save_to_matrix_buffer(uint32_t* buf,
                               ZSTD_DCtx* decomp_ctx = nullptr)
    { save_to_buffs(buf, buf+num_peaks, buf+2*num_peaks, buf+3*num_peaks, nullptr, nullptr, nullptr, decomp_ctx); };

    friend class TimsDataHandle;
};

template<typename Visitor>
OPENTIMS_FORCE_INLINE void TimsFrame::walk(const DecompressedView& data, Visitor&& visit) const
{
    // In chunks that stay in L1: decode_run() un-shuffles and corrects with the
    // vector kernels (simd_kernels.h) and runs the TOF sums; this loop only visits.
    constexpr uint32_t chunk_size = 1024;
    uint32_t scans[chunk_size], tofs[chunk_size], intensities[chunk_size];
    PeakCursor cursor;
    const uint32_t nnum_peaks = num_peaks;
    while(cursor.peak < nnum_peaks)
    {
        const uint32_t n = std::min(chunk_size, nnum_peaks - cursor.peak);
        decode_run(data, cursor, scans, tofs, intensities, n);
        for(uint32_t i = 0; i < n; i++)
            visit(scans[i], tofs[i], intensities[i]);
    }
}

template<typename Visitor>
OPENTIMS_FORCE_INLINE void TimsFrame::for_each_peak(Visitor&& visit, char* decompression_buffer, ZSTD_DCtx* decomp_ctx) const
{
    if(num_peaks == 0)
        return;
    if(num_scans == 0)
        throw_corrupted("has peaks, but no scans");

    std::unique_ptr<char[]> own_buffer;
    if(decompression_buffer == nullptr)
    {
        own_buffer.reset(new char[data_size_bytes()]);  // not zeroed: decompression writes it
        decompression_buffer = own_buffer.get();
    }
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> own_ctx(nullptr, &ZSTD_freeDCtx);
    if(decomp_ctx == nullptr)
    {
        own_ctx.reset(ZSTD_createDCtx());
        if(!own_ctx)
            throw std::bad_alloc();
        decomp_ctx = own_ctx.get();
    }
    walk(decompress_into(decompression_buffer, decomp_ctx), visit);
}

class BrukerTof2MzConverter;
class Tof2MzConverter;
class Tof2MzConverterFactory;
class BrukerScan2InvIonMobilityConverter;
class Scan2InvIonMobilityConverter;
class Scan2InvIonMobilityConverterFactory;

class TimsDataHandle
{
friend class BrukerTof2MzConverter;
friend class BrukerScan2InvIonMobilityConverter;

private:
    const std::string tims_dir_path;
    mio::mmap_source tims_data_bin;
    std::unordered_map<uint32_t, TimsFrame> frame_descs;
    void read_sql(const std::string& tims_tdf_path);
    uint32_t _min_frame_id;
    uint32_t _max_frame_id;

    std::unique_ptr<char[]> decompression_buffer;
    size_t decomp_buffer_size;

    std::unique_ptr<uint32_t[]> _scan_ids_buffer;
    std::unique_ptr<uint32_t[]> _tofs_buffer;
    std::unique_ptr<uint32_t[]> _intensities_buffer;

    // Owned, so that a constructor throwing after init() created it does not leak it.
    std::unique_ptr<ZSTD_DCtx, size_t(*)(ZSTD_DCtx*)> zstd_dctx;

    // Held while the single-threaded extraction path decodes with decompression_buffer
    // and zstd_dctx. A concurrent extraction from another thread does not wait for it:
    // it decodes with scratch of its own, so const-style use of a handle (extraction,
    // TIC, peak sums, conversion) is safe from several threads at once.
    std::mutex scratch_mutex;

public:
    size_t get_decomp_buffer_size() const { return decomp_buffer_size; };
    const std::string& get_tims_dir_path() const { return tims_dir_path; };
    std::unique_ptr<Tof2MzConverter> tof2mz_converter;
    std::unique_ptr<Scan2InvIonMobilityConverter> scan2inv_ion_mobility_converter;

private:
    void init(pressure_compensation_strategy pcs,
             Tof2MzConverterFactory* tof_factory = nullptr,
             Scan2InvIonMobilityConverterFactory* im_factory = nullptr);

#ifdef OPENTIMS_BUILDING_R
    void* setupFromAnalysisList(const Rcpp::List& analysis_tdf);
    // GlobalMetadata (Key, Value) rows, read on the R side; replaces SQL queries in R builds.
    std::vector<std::pair<std::string, std::string>> global_metadata;
#endif /* OPENTIMS_BUILDING_R */

    TimsDataHandle(const std::string& tims_tdf_bin_path,
                   const std::string& tims_tdf_path,
                   const std::string& tims_data_dir,
                   pressure_compensation_strategy pcs = NoPressureCompensation,
                   Tof2MzConverterFactory* tof_factory = nullptr,
                   Scan2InvIonMobilityConverterFactory* im_factory = nullptr
                );

    void set_converter(std::unique_ptr<Tof2MzConverter>&& converter);
    void set_converter(std::unique_ptr<Scan2InvIonMobilityConverter>&& converter);

public:

    //! Open TimsTOF dataset.
    /**
     * Open a TimsTOF dataset (read-only access supported). Return a handle using which
     * Tims data may be retrieved.
     *
     * @param Path to the dataset (typically a *.d directory, containing a analysis.tdf
     * and analysis.tdf_bin files).
     */
    TimsDataHandle(const std::string& tims_data_dir,
                   pressure_compensation_strategy pcs = NoPressureCompensation,
                   Tof2MzConverterFactory* tof_factory = nullptr,
                   Scan2InvIonMobilityConverterFactory* im_factory = nullptr);

#ifdef OPENTIMS_BUILDING_R
    //! Internal use only.
    TimsDataHandle(const std::string& tims_data_dir,
                   const Rcpp::List& analysis_tdf,
                   const Rcpp::CharacterVector& metadata_keys,
                   const Rcpp::CharacterVector& metadata_values,
                   pressure_compensation_strategy pcs = NoPressureCompensation);

    const std::vector<std::pair<std::string, std::string>>& get_global_metadata() const { return global_metadata; };
#endif /* OPENTIMS_BUILDING_R */

    //! Convert tof indices to m/z with a lookup table filled by Bruker's library for `frame`.
    /**
     * Faster than calling Bruker's library for every frame (which can only be done by one
     * thread at a time), exact for `frame` and approximate for other frames. Can be called
     * again with another frame; std::nullopt returns to exact conversion. Only available
     * with Bruker's conversion. Must not be called while frames are being extracted.
     */
    void set_mz_lookup_frame(std::optional<uint32_t> frame);

    //! Convert scans to inverse ion mobility with a lookup table filled by Bruker's library for `frame`.
    /**
     * As set_mz_lookup_frame(). Exact for all frames unless per-frame pressure compensation is used.
     */
    void set_inv_ion_mobility_lookup_frame(std::optional<uint32_t> frame);

    //! Close and deallocate the TimsTOF data handle (destructor).
    ~TimsDataHandle();

    //! Access a single frame by its ID.
    TimsFrame& get_frame(uint32_t frame_no);

    //! Access a dictionary containing all the frames from this dataset, keyed by ID.
    std::unordered_map<uint32_t, TimsFrame>& get_frame_descs();

    //! Returns the total number of MS peaks in this handle.
    size_t no_peaks_total() const;

    //! Count the peaks in a subset of frames
    /**
     * Returns the total number of peaks in the frames with given indexes.
     *
     * @param indexes    Indexes of frames to count
     * @param no_indexes Number of indexes (and length of the indexes[] table).
     */
    size_t no_peaks_in_frames(const uint32_t indexes[],
                              size_t no_indexes);

    //! Count the peaks in a subset of frames
    /**
     * Returns the total number of peaks in the frames with given indexes.
     *
     * @param indexes    Indexes of frames to count
     */
    size_t no_peaks_in_frames(const std::vector<uint32_t>& indexes)
    { return no_peaks_in_frames(indexes.data(), indexes.size()); };

    //! Count the peaks in a subset of frames, selected by a slice
    /**
     * Returns the total number of peaks in frames with IDs contained
     * in the start:stop:end slice
     */
    size_t no_peaks_in_slice(uint32_t start,
                             uint32_t end,
                             uint32_t step);

    //! Access the lowest id of a valid frame from this dataset.
    uint32_t min_frame_id() const { return _min_frame_id; };

    //! Access the highest id of a valid frame from this dataset.
    uint32_t max_frame_id() const { return _max_frame_id; };

    //! Check whether a frame with provided ID exists in the dataset.
    bool has_frame(uint32_t frame_id) const { return frame_descs.count(frame_id) > 0; };

    //! This function is deprecated, and left deliberately undocumented; do not use.
    void extract_frames(const uint32_t* indexes,
                        size_t no_indexes,
                        uint32_t* result);

    //! This function is deprecated, and left deliberately undocumented; do not use.
    void extract_frames(const std::vector<uint32_t>& indexes,
                        uint32_t* result)
    { extract_frames(indexes.data(), indexes.size(), result); };

    //! This function is deprecated, and left deliberately undocumented; do not use.
    void extract_frames_slice(uint32_t start,
                              uint32_t end,
                              uint32_t step,
                              uint32_t* result);

    //! This function is deprecated, and left deliberately undocumented; do not use.
    void extract_frames(const uint32_t* indexes,
                        size_t no_indexes,
                        uint32_t* frame_ids,
                        uint32_t* scan_ids,
                        uint32_t* tofs,
                        uint32_t* intensities,
                        double* mzs,
                        double* inv_ion_mobilities,
                        double* retention_times);

    //! Extract a subset of frames, selected by indexes, filling provided buffers with MS peak data.
    /**
     * The data is saved to the passed buffers - if some of this data is unnecessary, then nullptr
     * may be passed as the corresponding pointer.
     * The buffers are passed and returned by columns. Each row corresponds to one MS peak.
     * Each buffer must be able to hold at least no_peaks_in_frames(indexes) values.
     *
     * @param indexes       Set of indexes of frames for which data is to be obtained.
     * @param frame_ids     The IDs of frames containing the associated peaks.
     * @param scan_ids      IDs of the scan a peak comes from.
     * @param tofs          Times of Flight of peaks.
     * @param intensities   Signal intensities of peaks.
     * @param mzs           M/Z ratios of peaks.
     * @param inv_ion_mobilities    Inverse ion mobilities (in seconds).
     * @param retention_times       Retention times (in seconds).
     */
    void extract_frames(const std::vector<uint32_t>& indexes,
                        uint32_t* frame_ids,
                        uint32_t* scan_ids,
                        uint32_t* tofs,
                        uint32_t* intensities,
                        double* mzs,
                        double* inv_ion_mobilities,
                        double* retention_times)
    { extract_frames(indexes.data(),
                     indexes.size(),
                     frame_ids,
                     scan_ids,
                     tofs,
                     intensities,
                     mzs,
                     inv_ion_mobilities,
                     retention_times); };

    //! Extract a subset of frames, selected by a slice, filling provided buffers with MS peak data.
    /**
     * The data is saved to the passed buffers - if some of this data is unnecessary, then nullptr
     * may be passed as the corresponding pointer.
     * The buffers are passed and returned by columns. Each row corresponds to one MS peak.
     * Each buffer must be able to hold at least no_peaks_in_slice(start, stop, end) values.
     *
     * IDs of the returned frames come from start:stop:step slice.
     *
     * @param indexes       Start of the slice.
     * @param end           End of the slice.
     * @param step          Step of the slice.
     * @param frame_ids     The IDs of frames containing the associated peaks.
     * @param scan_ids      IDs of the scan a peak comes from.
     * @param tofs          Times of Flight of peaks.
     * @param intensities   Signal intensities of peaks.
     * @param mzs           M/Z ratios of peaks.
     * @param inv_ion_mobilities    Inverse ion mobilities (in seconds).
     * @param retention_times       Retention times (in seconds).
     */
    void extract_frames_slice(uint32_t start,
                              uint32_t end,
                              uint32_t step,
                              uint32_t* frame_ids,
                              uint32_t* scan_ids,
                              uint32_t* tofs,
                              uint32_t* intensities,
                              double* mzs,
                              double* inv_ion_mobilities,
                              double* retention_times);

    //! Extract a subset of frames, selected by indexes, into contiguous columns.
    /**
     * As the overloads taking one pointer per column, with the columns in a
     * PeakColumns: the only way to get raw_intensities. Each column present must
     * hold no_peaks_in_frames(indexes, no_indexes) values; frame after frame, in
     * the order of indexes.
     */
    void extract_frames(const uint32_t* indexes,
                        size_t no_indexes,
                        const PeakColumns& columns);

    //! Extract a subset of frames, selected by indexes, filling provided buffers with MS peak data.
    /**
     * The data is saved to the passed arrays of buffers - if some of this data is unnecessary, then
     * nullptr-filled array may be passed as the corresponding argument.
     *
     * Each array (for example scan_ids array) must hold indexes.size() pointers.
     * Each of these pointers must be a nullptr, or must point to a block of memory
     * able to hold enough values: for example array pointed to by tofs[13] must be able
     * to hold this->get_frame(indexes[13]).num_peaks values.
     *
     * @param indexes       Set of indexes of frames for which data is to be obtained.
     * @param frame_ids     The IDs of frames containing the associated peaks.
     * @param scan_ids      IDs of the scan a peak comes from.
     * @param tofs          Times of Flight of peaks.
     * @param intensities   Signal intensities of peaks.
     * @param mzs           M/Z ratios of peaks.
     * @param inv_ion_mobilities    Inverse ion mobilities (in seconds).
     * @param retention_times       Retention times (in seconds).
     */
    void extract_frames(const std::vector<uint32_t>& indexes,
                        uint32_t* const * frame_ids,
                        uint32_t* const * scan_ids,
                        uint32_t* const * tofs,
                        uint32_t* const * intensities,
                        double* const * mzs,
                        double* const * inv_ion_mobilities,
                        double* const * retention_times);

    void allocate_buffers();

    //! Output buffers for one requested frame; nullptr for columns not wanted.
    using FrameOutput = PeakColumns;

private:
    // Calls visit(k, worker, frame, buffer, ctx) for k in [0, no_indexes) on n_threads
    // threads, handing frames out in the order given; each thread owns a decompression
    // buffer of decomp_buffer_size bytes and a zstd context. worker numbers the threads
    // from 0; before_visiting, if given, is first called once with their number. The
    // first exception is rethrown on the calling thread once all threads have stopped.
    void run_on_frames(const uint32_t* indexes,
                       size_t no_indexes,
                       size_t n_threads,
                       const std::function<void(size_t, size_t, const TimsFrame&, char*, ZSTD_DCtx*)>& visit,
                       const std::function<void(size_t)>& before_visiting = nullptr);

    // As the public decode_frames(), calling before_decoding(n_threads) once the
    // number of decoding threads is settled, before any output is written.
    void decode_frames(const uint32_t* indexes,
                       size_t no_indexes,
                       const std::vector<FrameOutput>& outputs,
                       const std::function<void(size_t)>& before_decoding);

public:
    // Decode the requested frames into their outputs, in parallel when possible.
    void decode_frames(const uint32_t* indexes,
                       size_t no_indexes,
                       const std::vector<FrameOutput>& outputs);

    // Decode frames into contiguous output columns, in parallel when possible.
    void extract_frames_contiguous(const uint32_t* indexes,
                                   size_t no_indexes,
                                   const PeakColumns& columns);
    void extract_frames_contiguous(const uint32_t* indexes,
                                   size_t no_indexes,
                                   uint32_t* frame_ids,
                                   uint32_t* scan_ids,
                                   uint32_t* tofs,
                                   uint32_t* intensities,
                                   double* mzs,
                                   double* inv_ion_mobilities,
                                   double* retention_times);

    inline void ensure_buffers_allocated() { if(_scan_ids_buffer) return; allocate_buffers(); };

    void free_buffers();

    //! Return the maximal number of peaks in the biggest frame in this dataset.
    size_t max_peaks_in_frame();

    //! Expermental API - use discouraged.
    size_t expose_frame(size_t frame_id);

    //! Expermental API - use discouraged.
    const std::unique_ptr<uint32_t[]>& scan_ids_buffer() { return _scan_ids_buffer; };

    //! Expermental API - use discouraged.
    const std::unique_ptr<uint32_t[]>& tofs_buffer() { return _tofs_buffer; };

    //! Expermental API - use discouraged.
    const std::unique_ptr<uint32_t[]>& intensities_buffer() { return _intensities_buffer; };

    //! Call a function on each of the given frames, in parallel.
    /**
     * Calls visit(k, worker, frame, decompression_buffer, decomp_ctx) once for every k
     * in [0, no_indexes), where frame is the frame with id indexes[k]. Runs on the
     * opentims worker threads (see set_num_threads()), which take frames in the order
     * given, so frames sorted by id are read from analysis.tdf_bin nearly sequentially.
     * Frame ids may repeat. Each thread owns its decompression buffer (large enough for
     * any frame of this dataset) and zstd context, to pass on to
     * TimsFrame::for_each_peak() or TimsFrame::save_to_buffs().
     *
     * worker, in [0, n_workers), says which thread runs the call: per-thread scratch
     * memory belongs in a vector indexed by it. before_visiting(n_workers), if given,
     * is called once on the calling thread before any visit, to size such vectors. (A
     * thread_local with a destructor would do instead, but it crashes MinGW builds,
     * R's on Windows among them, when the worker threads exit.)
     *
     * visit runs concurrently: it must be thread-safe, and should not call the m/z or
     * 1/K0 converters. If it throws, the remaining frames are skipped and the first
     * exception is rethrown here once all threads have stopped: as it was when one
     * thread ran, otherwise as std::runtime_error with its message (std::bad_alloc stays
     * std::bad_alloc).
     */
    void for_each_frame(const uint32_t* indexes,
                        size_t no_indexes,
                        const std::function<void(size_t, size_t, const TimsFrame&, char*, ZSTD_DCtx*)>& visit,
                        const std::function<void(size_t)>& before_visiting = nullptr);

    //! Sum peak intensities within per-scan TOF ranges, frame by frame, in parallel.
    /**
     * For each frame k (id frame_ids[k]) and region r, sums the intensities of the
     * frame's peaks whose TOF lies in [tof_start[r*n_scans + s], tof_stop[r*n_scans + s]),
     * where s is the peak's scan id; a range with start >= stop is empty. Two sums are
     * written per frame and region:
     *   result[(k*n_regions + r)*2 + 0]: peaks with intensity >= min_intensity only,
     *   result[(k*n_regions + r)*2 + 1]: every peak in the range.
     * Regions are independent and may overlap.
     *
     * Each frame is decompressed once for all regions and no peak is stored, which makes
     * this much faster than extracting the frames and summing afterwards. Intensities are
     * those extract_frames() returns. Runs on the opentims worker threads, as
     * for_each_frame(); frame ids may repeat.
     *
     * @param n_scans   Length of each region's range arrays; must be at least the number
     *                  of scans of every requested frame.
     * @param result    Must hold no_frames * n_regions * 2 values.
     */
    void sum_intensity_in_tof_ranges(const uint32_t* frame_ids,
                                     size_t no_frames,
                                     const int64_t* tof_start,
                                     const int64_t* tof_stop,
                                     size_t n_regions,
                                     size_t n_scans,
                                     uint64_t min_intensity,
                                     uint64_t* result);

    //! Obtain the Total Ionic Current for each frame present in the spectrum
    /** The data is saved to the argument buffer - which must be able to hold at least
     * max_frame_id() - min_frame_id() + 1 values (none if the dataset has no frames).
     * The number at nth index corresponds to frame min_frame_id() + n; indexes of frame
     * ids absent from the dataset are set to 0.
     */
    void per_frame_TIC(uint32_t* result);

    friend int tims_sql_callback(void* out, int cols, char** row, char** colnames);

    friend class TimsFrame;
};
