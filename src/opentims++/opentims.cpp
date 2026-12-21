/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <cstring>
#include <atomic>
#include <vector>
#include <iostream>
#include <memory>
#include <new>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <algorithm>
#include <exception>
#include <mutex>
#include <unordered_map>


#include "platform.h"
#if defined(OPENTIMS_UNIX)
#include <sys/mman.h>   // mincore
#endif
#ifdef OPENTIMS_BUILDING_R
#include <zstd.h>
#else
#include "zstd/zstd.h"
#endif
#include <functional>
#include "opentims.h"
#include "huge_pages.h"
#include "tof2mz_converter.h"
#include "scan2inv_ion_mobility_converter.h"
#include "thread_mgr.h"
#include "parse_number.h"
#ifndef OPENTIMS_BUILDING_R
#include "sqlite_helper.h"
#endif

TimsFrame::TimsFrame(uint32_t _id,
                     uint32_t _num_scans,
                     uint32_t _num_peaks,
                     uint32_t _msms_type,
                     double _intensity_correction,
                     double _time,
                     uint64_t _tims_bin_offset,
                     TimsDataHandle& parent_hndl
                     )
:
    tims_bin_offset(_tims_bin_offset),
    parent_tdh(parent_hndl),
    id(_id),
    num_scans(_num_scans),
    num_peaks(_num_peaks),
    msms_type(_msms_type),
    intensity_correction(_intensity_correction),
    time(_time)
{}

TimsFrame TimsFrame::TimsFrameFromSql(char** sql_row, TimsDataHandle& parent_handle)
{
    if(sql_row == nullptr)
        throw std::runtime_error("TimsFrameFromSql: null SQL row");
    for(int i = 0; i < 7; i++)
        if(sql_row[i] == nullptr)
            throw std::runtime_error("TimsFrameFromSql: null value in SQL column " + std::to_string(i));

    return TimsFrame(
            static_cast<uint32_t>(std::strtoull(sql_row[0], nullptr, 10)),
            static_cast<uint32_t>(std::strtoull(sql_row[1], nullptr, 10)),
            static_cast<uint32_t>(std::strtoull(sql_row[2], nullptr, 10)),
            static_cast<uint32_t>(std::strtoull(sql_row[3], nullptr, 10)),
            100.0 / parse_double_c_locale(sql_row[4]),
            parse_double_c_locale(sql_row[5]),
            std::strtoull(sql_row[6], nullptr, 10),
            parent_handle
    );
}

void TimsFrame::print() const
{
#ifndef OPENTIMS_BUILDING_R
    std::cout << "Frame description: id: " << id << ", num_scans: " << num_scans << ", num_peaks: " << num_peaks << std::endl;
#endif
}


[[noreturn]] static void throw_corrupted_frame(uint32_t frame_id, const std::string& what)
{
    throw std::runtime_error("Frame " + std::to_string(frame_id) + ": " + what + ". File is either truncated or corrupted.");
}

void TimsFrame::throw_corrupted(const char* what) const
{
    throw_corrupted_frame(id, what);
}

TimsFrame::DecompressedView TimsFrame::decompress_into(char* decompression_buffer, ZSTD_DCtx* decomp_ctx) const
{
    const size_t file_size = parent_tdh.tims_data_bin.size();
    if(tims_bin_offset > file_size || file_size - tims_bin_offset < 8)
        throw_corrupted_frame(id, "data starts beyond the end of analysis.tdf_bin");

    // Packets are not 4-byte aligned in the file: copy the header words out
    // rather than dereferencing a cast pointer.
    const char* tims_bin_frame = parent_tdh.tims_data_bin.data() + tims_bin_offset;
    uint32_t tims_packet_size;
    std::memcpy(&tims_packet_size, tims_bin_frame, sizeof(tims_packet_size));
    uint32_t header_num_scans;
    std::memcpy(&header_num_scans, tims_bin_frame + 4, sizeof(header_num_scans));
    if(header_num_scans != num_scans)
        throw_corrupted_frame(id, "analysis.tdf_bin holds " + std::to_string(header_num_scans) + " scans, but the Frames table says " + std::to_string(num_scans));

    if(tims_packet_size < 8 || tims_packet_size > file_size - tims_bin_offset)
        throw_corrupted_frame(id, "compressed data size (" + std::to_string(tims_packet_size) + " bytes) is invalid or extends beyond the end of analysis.tdf_bin");

    size_t dsbytes = data_size_bytes();

    size_t dec_result = ZSTD_decompressDCtx(decomp_ctx, decompression_buffer, dsbytes, tims_bin_frame + 8, tims_packet_size - 8);
    if(ZSTD_isError(dec_result))
    {
        std::string err = "Frame " + std::to_string(id) + ": error uncompressing frame, error code: ";
        err += std::to_string(dec_result);
        err += " (";
        err += ZSTD_getErrorName(dec_result);
        err += "). File is either corrupted, or in a (yet) unsupported variant of the format.";
        throw std::runtime_error(err);
    }
    if(dec_result != dsbytes)
        throw_corrupted_frame(id, "decompressed to " + std::to_string(dec_result) + " bytes, but NumScans and NumPeaks imply " + std::to_string(dsbytes));

    const size_t dsints = data_size_ints();
    DecompressedView ret;
    ret.bytes0 = decompression_buffer;
    ret.bytes1 = ret.bytes0 + dsints;
    ret.bytes2 = ret.bytes1 + dsints;
    ret.bytes3 = ret.bytes2 + dsints;
    return ret;
}

void TimsFrame::decompress(char* decompression_buffer, ZSTD_DCtx* decomp_ctx)
{
    std::unique_ptr<char[]> own_buffer;
    if(decompression_buffer == nullptr)
    {
        own_buffer.reset(new char[data_size_bytes()]);  // not zeroed: decompression writes it
        decompression_buffer = own_buffer.get();
    }
    cached = decompress_into(decompression_buffer, decomp_ctx != nullptr ? decomp_ctx : parent_tdh.zstd_dctx.get());
    back_buffer = std::move(own_buffer);
}

void TimsFrame::close()
{
    cached = DecompressedView();
    back_buffer.reset(nullptr);
}

void TimsFrame::save_to_buffs(uint32_t* frame_ids,
                              uint32_t* scan_ids,
                              uint32_t* tofs,
                              uint32_t* intensities,
                              double* mzs,
                              double* inv_ion_mobilities,
                              double* retention_times,
                              ZSTD_DCtx* decomp_ctx)
{
    if(num_peaks == 0)
        return;
    if(num_scans == 0)
        throw_corrupted_frame(id, "has peaks, but no scans");

    const PeakColumns out{frame_ids, scan_ids, tofs, intensities, mzs, inv_ion_mobilities, retention_times};
    if(cached.bytes0 != nullptr)
        decode(cached, out);
    else
        decode(decompress_into(parent_tdh.decompression_buffer.get(), decomp_ctx != nullptr ? decomp_ctx : parent_tdh.zstd_dctx.get()),
               out);
}

void TimsFrame::save_to_buffs(uint32_t* frame_ids,
                              uint32_t* scan_ids,
                              uint32_t* tofs,
                              uint32_t* intensities,
                              double* mzs,
                              double* inv_ion_mobilities,
                              double* retention_times,
                              char* decompression_buffer,
                              ZSTD_DCtx* decomp_ctx) const
{
    save_to_buffs(PeakColumns{frame_ids, scan_ids, tofs, intensities, mzs, inv_ion_mobilities, retention_times},
                  decompression_buffer, decomp_ctx);
}

void TimsFrame::save_to_buffs(const PeakColumns& columns, char* decompression_buffer, ZSTD_DCtx* decomp_ctx) const
{
    if(num_peaks == 0)
        return;
    if(num_scans == 0)
        throw_corrupted_frame(id, "has peaks, but no scans");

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
    decode(decompress_into(decompression_buffer, decomp_ctx), columns);
}

void TimsFrame::decode_run(const DecompressedView& data, PeakCursor& cursor,
                           uint32_t* scan_ids, uint32_t* tofs, uint32_t* intensities, uint32_t n,
                           ScanRuns* runs, uint32_t* raw_intensities) const
{
    const opentims_simd::DecodeKernels& kernels = opentims_simd::decode_kernels();

    const size_t word = num_scans + 2 * size_t(cursor.peak);
    if(raw_intensities == nullptr)
        kernels.unshuffle_correct(tofs, intensities,
                                  data.bytes0 + word, data.bytes1 + word, data.bytes2 + word, data.bytes3 + word,
                                  n, intensity_correction);
    else
    {
        kernels.unshuffle_pairs(tofs, raw_intensities,
                                data.bytes0 + word, data.bytes1 + word, data.bytes2 + word, data.bytes3 + word, n);
        if(intensities != nullptr)
        {
            std::copy_n(raw_intensities, n, intensities);
            kernels.correct_intensities(intensities, n, intensity_correction);
        }
    }

    // Moves the cursor to the next scan, reading its peak count from the headers.
    auto next_scan = [&]
    {
        if(cursor.started)
            cursor.scan++;
        cursor.started = true;
        if(cursor.scan >= num_scans)
            throw_corrupted("has peaks, but no scans");
        uint32_t no_peaks;
        if(cursor.scan + 1 < num_scans)
        {
            no_peaks = data[cursor.scan + 1] / 2;
            if(no_peaks > num_peaks - cursor.assigned)
                throw_corrupted("scan headers hold more peaks than NumPeaks");
        }
        else
            no_peaks = num_peaks - cursor.assigned;   // the last scan takes the rest
        cursor.assigned += no_peaks;
        cursor.left = no_peaks;
        // Starts at UINT32_MAX so that the first delta addition wraps around
        // correctly: the format stores 1-indexed deltas, so delta=1 means TOF index 0.
        cursor.accum_tof = static_cast<uint32_t>(-1);
    };

    if(runs != nullptr)
        runs->count = 0;
    uint32_t i = 0;
    while(i < n)
    {
        while(cursor.left == 0)
            next_scan();
        const uint32_t k = std::min(cursor.left, n - i);
        if(runs != nullptr)
        {
            runs->scans[runs->count] = cursor.scan;
            runs->lengths[runs->count] = k;
            runs->count++;
        }
        cursor.accum_tof = kernels.prefix_sum(tofs + i, k, cursor.accum_tof);
        if(scan_ids != nullptr)
            std::fill_n(scan_ids + i, k, cursor.scan);
        cursor.left -= k;
        i += k;
    }
    cursor.peak += n;

    // After the last peak, check the remaining scans' headers too: each must
    // claim no more peaks than are left (none).
    if(cursor.peak == num_peaks)
        while(cursor.scan + 1 < num_scans)
            next_scan();
}

void TimsFrame::decode(const DecompressedView& data, const PeakColumns& out, bool stream) const
{
    Tof2MzConverter& tof2mz = *parent_tdh.tof2mz_converter;
    Scan2InvIonMobilityConverter& scan2im = *parent_tdh.scan2inv_ion_mobility_converter;
    if((out.mzs == nullptr || tof2mz.cheap_to_call()) && (out.inv_ion_mobilities == nullptr || scan2im.cheap_to_call()))
        decode_fused(data, out, stream);
    else
        decode_by_columns(data, out);
}

void TimsFrame::decode_fused(const DecompressedView& data, const PeakColumns& out, bool stream) const
{
    uint32_t* const frame_ids = out.frame_ids;
    uint32_t* const scan_ids = out.scan_ids;
    uint32_t* const tofs = out.tofs;
    uint32_t* const intensities = out.intensities;
    uint32_t* const raw_intensities = out.raw_intensities;
    double* const mzs = out.mzs;
    double* const inv_ion_mobilities = out.inv_ion_mobilities;
    double* const retention_times = out.retention_times;

    // A chunk of peaks at a time, in L1: decoded, then converted (m/z per peak,
    // 1/K0 once per scan), then each requested column written to its output
    // once - with stores that bypass the caches if `stream`, for outputs far
    // larger than them.
    const opentims_simd::DecodeKernels& kernels = opentims_simd::decode_kernels();
    Tof2MzConverter& tof2mz = *parent_tdh.tof2mz_converter;
    Scan2InvIonMobilityConverter& scan2im = *parent_tdh.scan2inv_ion_mobility_converter;

    constexpr uint32_t chunk_size = 1024;
    uint32_t c_scans[chunk_size], c_tofs[chunk_size], c_intensities[chunk_size], c_raw[chunk_size];
    uint32_t run_scans[chunk_size], run_lengths[chunk_size];
    double c_doubles[chunk_size];
    ScanRuns runs{run_scans, run_lengths, 0};

    const uint32_t nnum_peaks = num_peaks;
    PeakCursor cursor;
    while(cursor.peak < nnum_peaks)
    {
        const uint32_t at = cursor.peak;
        const uint32_t n = std::min(chunk_size, nnum_peaks - at);
        // Without streaming, decode straight into the outputs present.
        uint32_t* d_scans = (!stream && scan_ids != nullptr) ? scan_ids + at : c_scans;
        uint32_t* d_tofs = (!stream && tofs != nullptr) ? tofs + at : c_tofs;
        // Corrected intensities are decoded somewhere unless only raw ones are wanted.
        uint32_t* d_intensities = intensities == nullptr ? (raw_intensities == nullptr ? c_intensities : nullptr)
                                : !stream ? intensities + at : c_intensities;
        uint32_t* d_raw = raw_intensities == nullptr ? nullptr : !stream ? raw_intensities + at : c_raw;
        decode_run(data, cursor, scan_ids != nullptr ? d_scans : nullptr, d_tofs, d_intensities, n,
                   inv_ion_mobilities != nullptr ? &runs : nullptr, d_raw);
        if(stream)
        {
            if(scan_ids != nullptr)
                kernels.stream_copy32(scan_ids + at, c_scans, n);
            if(tofs != nullptr)
                kernels.stream_copy32(tofs + at, c_tofs, n);
            if(intensities != nullptr)
                kernels.stream_copy32(intensities + at, c_intensities, n);
            if(raw_intensities != nullptr)
                kernels.stream_copy32(raw_intensities + at, c_raw, n);
        }
        if(mzs != nullptr)
        {
            if(stream)
            {
                tof2mz.convert(id, c_doubles, d_tofs, n);
                kernels.stream_copy32(reinterpret_cast<uint32_t*>(mzs + at), reinterpret_cast<const uint32_t*>(c_doubles), 2 * size_t(n));
            }
            else
                tof2mz.convert(id, mzs + at, d_tofs, n);
        }
        if(inv_ion_mobilities != nullptr)
        {
            scan2im.convert(id, c_doubles, run_scans, runs.count);
            double* out = inv_ion_mobilities + at;
            for(uint32_t r = 0; r < runs.count; r++)
            {
                if(stream)
                    kernels.stream_fill64(out, c_doubles[r], run_lengths[r]);
                else
                    std::fill_n(out, run_lengths[r], c_doubles[r]);
                out += run_lengths[r];
            }
        }
    }

    if(frame_ids != nullptr)
    {
        if(stream)
            kernels.stream_fill32(frame_ids, id, nnum_peaks);
        else
            std::fill_n(frame_ids, nnum_peaks, id);
    }
    if(retention_times != nullptr)
    {
        if(stream)
            kernels.stream_fill64(retention_times, time, nnum_peaks);
        else
            std::fill_n(retention_times, nnum_peaks, time);
    }
    if(stream)
        kernels.stream_fence();
}

void TimsFrame::decode_by_columns(const DecompressedView& data, PeakColumns out) const
{
    uint32_t* const frame_ids = out.frame_ids;
    uint32_t* scan_ids = out.scan_ids;
    uint32_t* tofs = out.tofs;
    uint32_t* intensities = out.intensities;
    uint32_t* const raw_intensities = out.raw_intensities;
    double* const mzs = out.mzs;
    double* const inv_ion_mobilities = out.inv_ion_mobilities;
    double* const retention_times = out.retention_times;

    // For converters that call Bruker's library: once per frame, as it takes a lock.
    std::unique_ptr<uint32_t[]> scan_ids_hndl;
    std::unique_ptr<uint32_t[]> tofs_hndl;
    std::unique_ptr<uint32_t[]> intensities_hndl;

    if(scan_ids == nullptr && inv_ion_mobilities != nullptr)
    {
        scan_ids_hndl = std::make_unique<uint32_t[]>(num_peaks);
        scan_ids = scan_ids_hndl.get();
    }
    if(tofs == nullptr)
    {
        tofs_hndl = std::make_unique<uint32_t[]>(num_peaks);
        tofs = tofs_hndl.get();
    }
    if(intensities == nullptr && raw_intensities == nullptr)
    {
        intensities_hndl = std::make_unique<uint32_t[]>(num_peaks);
        intensities = intensities_hndl.get();
    }

    const uint32_t nnum_peaks = num_peaks;

    constexpr uint32_t chunk_size = 2048;
    PeakCursor cursor;
    while(cursor.peak < nnum_peaks)
    {
        const uint32_t at = cursor.peak;
        const uint32_t n = std::min(chunk_size, nnum_peaks - at);
        decode_run(data, cursor, scan_ids == nullptr ? nullptr : scan_ids + at, tofs + at,
                   intensities == nullptr ? nullptr : intensities + at, n, nullptr,
                   raw_intensities == nullptr ? nullptr : raw_intensities + at);
    }

    if(mzs != nullptr)
        parent_tdh.tof2mz_converter->convert(id, mzs, tofs, nnum_peaks);

    if(frame_ids != nullptr)
        std::fill_n(frame_ids, nnum_peaks, id);

    if(retention_times != nullptr)
        std::fill_n(retention_times, nnum_peaks, time);

    if(inv_ion_mobilities != nullptr)
        parent_tdh.scan2inv_ion_mobility_converter->convert(id, inv_ion_mobilities, scan_ids, nnum_peaks);
}

int tims_sql_callback(void* out, int cols, char** row, char**)
{
    if(cols != 7 || row == nullptr || row[0] == nullptr)
        throw std::runtime_error("Frames table: unexpected row (null Id, or wrong number of columns)");
    uint32_t frame_id = atol(row[0]);
    TimsDataHandle* hndl = reinterpret_cast<TimsDataHandle*>(out);
    hndl->frame_descs.emplace(frame_id, TimsFrame::TimsFrameFromSql(row, *hndl));
    return 0;
}

void check_compression_type(const char* compression_type)
{
    if(atoi(compression_type) != 2)
    {
        std::string error_msg = "Compression algorithm used in your TDF dataset: ";
        error_msg += compression_type;
        error_msg += " is not (yet) supported by OpenTIMS. Right now only algorithm 2 (zstd) is supported.";
        throw std::runtime_error(error_msg);
    }
}

int check_compression(void*, int cols, char** row, char**)
{
    if(cols != 1 || row == nullptr || row[0] == nullptr)
        throw std::runtime_error("GlobalMetadata: TimsCompressionType has no value");
    check_compression_type(row[0]);
    return 0;
}

void TimsDataHandle::read_sql(const std::string& tims_tdf_path)
{
#ifndef OPENTIMS_BUILDING_R
    RAIISqlite DB(tims_tdf_path);

    const std::string sql = "SELECT Id, NumScans, NumPeaks, MsMsType, AccumulationTime, Time, TimsId from Frames;";

    DB.query(sql, tims_sql_callback, this);
    DB.query("SELECT Value FROM GlobalMetadata WHERE Key == \"TimsCompressionType\";", check_compression, nullptr);
#endif
}


void TimsDataHandle::init(pressure_compensation_strategy pcs,
                          Tof2MzConverterFactory* tof_factory,
                          Scan2InvIonMobilityConverterFactory* im_factory)
{
    _min_frame_id = (std::numeric_limits<uint32_t>::max)();
    _max_frame_id = (std::numeric_limits<uint32_t>::min)();
    decomp_buffer_size = 0;
    for(auto it = frame_descs.begin(); it != frame_descs.end(); it++)
    {
        _min_frame_id = (std::min)(_min_frame_id, it->first);
        _max_frame_id = (std::max)(_max_frame_id, it->first);
        decomp_buffer_size = (std::max)(decomp_buffer_size, it->second.data_size_bytes());
    }
    decompression_buffer.reset(new char[decomp_buffer_size]);  // not zeroed: decompression writes it

    zstd_dctx.reset(ZSTD_createDCtx());

    tof2mz_converter = tof_factory
        ? tof_factory->produce(*this, pcs)
        : DefaultTof2MzConverterFactory::produceDefaultConverterInstance(*this, pcs);
    scan2inv_ion_mobility_converter = im_factory
        ? im_factory->produce(*this, pcs)
        : DefaultScan2InvIonMobilityConverterFactory::produceDefaultConverterInstance(*this, pcs);
}

TimsDataHandle::TimsDataHandle(const std::string& tims_tdf_bin_path, const std::string& tims_tdf_path, const std::string& tims_data_dir, pressure_compensation_strategy pcs, Tof2MzConverterFactory* tof_factory, Scan2InvIonMobilityConverterFactory* im_factory)
: tims_dir_path(tims_data_dir), tims_data_bin(tims_tdf_bin_path), zstd_dctx(nullptr, &ZSTD_freeDCtx)
{
#ifndef OPENTIMS_BUILDING_R
    read_sql(tims_tdf_path);
    init(pcs, tof_factory, im_factory);
#else
    // R builds: the R-side constructor fills frames and metadata first, then calls init() itself.
    (void)tims_tdf_path; (void)pcs; (void)tof_factory; (void)im_factory;
#endif
}

TimsDataHandle::TimsDataHandle(const std::string& tims_data_dir, pressure_compensation_strategy pcs, Tof2MzConverterFactory* tof_factory, Scan2InvIonMobilityConverterFactory* im_factory)
: TimsDataHandle(tims_data_dir + "/analysis.tdf_bin", tims_data_dir + "/analysis.tdf", tims_data_dir, pcs, tof_factory, im_factory)
{}

#ifdef OPENTIMS_BUILDING_R

union braindead_r
{
    double as_dbl;
    int64_t as_int;
};

template<typename T> std::vector<T> braindead_r_extract_as_int(const SEXP& vec)
{
    /* Quick and dirty workaround for R being braindead.
     * R holds integers as either IntegerVector or as NumericVector depending on size.
     * Converting a NumericVector to IntegerVector fails silently, giving zeros.
     * This function forces it to a sensible C++ int type.
     */

    std::vector<T> res;

    if(Rf_isInteger(vec))
    {
        Rcpp::IntegerVector vint(vec);
        res.reserve(vint.size());
        for(int ii=0; ii<vint.size(); ii++)
            res.push_back(vint[ii]);
        return res;
    }
    else
    {
        braindead_r converter;
        Rcpp::NumericVector vnum(vec);
        res.reserve(vnum.size());
        for(int ii=0; ii<vnum.size(); ii++)
        {
            converter.as_dbl = vnum[ii];
            res.push_back(converter.as_int);
        }
        return res;
    }
}

TimsDataHandle::TimsDataHandle(const std::string& tims_data_dir,
                               const Rcpp::List& analysis_tdf,
                               const Rcpp::CharacterVector& metadata_keys,
                               const Rcpp::CharacterVector& metadata_values,
                               pressure_compensation_strategy pcs) :
TimsDataHandle(tims_data_dir, pcs)
{
    for(R_xlen_t ii = 0; ii < metadata_keys.size(); ii++)
    {
        if(Rcpp::CharacterVector::is_na(metadata_keys[ii]) || Rcpp::CharacterVector::is_na(metadata_values[ii]))
            continue;
        global_metadata.emplace_back(Rcpp::as<std::string>(metadata_keys[ii]), Rcpp::as<std::string>(metadata_values[ii]));
    }

    for(const auto& [key, value] : global_metadata)
        if(key == "TimsCompressionType")
            check_compression_type(value.c_str());

    std::vector<uint32_t> ids = braindead_r_extract_as_int<uint32_t>(analysis_tdf("Id"));
    std::vector<uint32_t> num_scans = braindead_r_extract_as_int<uint32_t>(analysis_tdf("NumScans"));
    std::vector<uint32_t> num_peaks = braindead_r_extract_as_int<uint32_t>(analysis_tdf("NumPeaks"));
    std::vector<uint32_t> msms_type = braindead_r_extract_as_int<uint32_t>(analysis_tdf("MsMsType"));
    Rcpp::NumericVector accum_time = analysis_tdf("AccumulationTime");
    Rcpp::NumericVector time = analysis_tdf("Time");
    std::vector<uint64_t> tims_id = braindead_r_extract_as_int<uint64_t>(analysis_tdf("TimsId"));

    for(size_t ii = 0; ii < ids.size(); ii++)
    {
        frame_descs.emplace(ids[ii], TimsFrame(
                ids[ii],
                num_scans[ii],
                num_peaks[ii],
                msms_type[ii],
                100.0 / accum_time[ii],
                time[ii],
                tims_id[ii],
                *this));
    }

    init(pcs);
}
#endif

void TimsDataHandle::set_mz_lookup_frame(std::optional<uint32_t> frame)
{
    auto* bruker = dynamic_cast<BrukerTof2MzConverter*>(tof2mz_converter.get());
    if(bruker == nullptr)
        throw std::runtime_error("m/z lookup tables need Bruker's conversion; the open-source conversion is the same for all frames");
    bruker->set_lookup_frame(*this, frame);
}

void TimsDataHandle::set_inv_ion_mobility_lookup_frame(std::optional<uint32_t> frame)
{
    auto* bruker = dynamic_cast<BrukerScan2InvIonMobilityConverter*>(scan2inv_ion_mobility_converter.get());
    if(bruker == nullptr)
        throw std::runtime_error("inverse ion mobility lookup tables need Bruker's conversion; the open-source conversion is the same for all frames");
    bruker->set_lookup_frame(*this, frame);
}

TimsDataHandle::~TimsDataHandle() {}


TimsFrame& TimsDataHandle::get_frame(uint32_t frame_no)
{
    return frame_descs.at(frame_no);
}

std::unordered_map<uint32_t, TimsFrame>& TimsDataHandle::get_frame_descs()
{
    return frame_descs;
}

size_t TimsDataHandle::no_peaks_in_frames(const uint32_t* indexes, size_t no_indexes)
{
    size_t ret = 0;
    for(size_t ii = 0; ii < no_indexes; ii++)
        ret += frame_descs.at(indexes[ii]).num_peaks;
    return ret;

}

size_t TimsDataHandle::no_peaks_in_slice(uint32_t start, uint32_t end, uint32_t step)
{
    if(step == 0)
        throw std::runtime_error("no_peaks_in_slice: step must be > 0");
    size_t ret = 0;
    for(uint64_t ii = start; ii < end; ii += step)
        ret += frame_descs.at(ii).num_peaks;
    return ret;
}

size_t TimsDataHandle::no_peaks_total() const
{
    size_t ret = 0;
    for(auto it = frame_descs.begin(); it != frame_descs.end(); it++)
        ret += it->second.num_peaks;
    return ret;
}

void TimsDataHandle::set_converter(std::unique_ptr<Tof2MzConverter>&& converter)
{
    if(converter)
        tof2mz_converter = std::move(converter);
    else
        tof2mz_converter = DefaultTof2MzConverterFactory::produceDefaultConverterInstance(*this);
}

void TimsDataHandle::set_converter(std::unique_ptr<Scan2InvIonMobilityConverter>&& converter)
{
    if(converter)
        scan2inv_ion_mobility_converter = std::move(converter);
    else
        scan2inv_ion_mobility_converter = DefaultScan2InvIonMobilityConverterFactory::produceDefaultConverterInstance(*this);
}

void TimsDataHandle::extract_frames(const uint32_t* indexes,
                                    size_t no_indexes,
                                    uint32_t* result)
{
    size_t no_peaks = no_peaks_in_frames(indexes, no_indexes);
    extract_frames_contiguous(indexes, no_indexes,
                              result, result + no_peaks, result + 2*no_peaks, result + 3*no_peaks,
                              nullptr, nullptr, nullptr);
}


void TimsDataHandle::extract_frames_slice(uint32_t start,
                                          uint32_t end,
                                          uint32_t step,
                                          uint32_t* result)
{
    if(step == 0)
        throw std::runtime_error("extract_frames_slice: step must be > 0");
    std::vector<uint32_t> indexes;
    for(uint64_t ii = start; ii < end; ii += step)
        indexes.push_back(ii);
    extract_frames(indexes.data(), indexes.size(), result);
}


void TimsDataHandle::extract_frames(const uint32_t* indexes,
                                    size_t no_indexes,
                                    uint32_t* frame_ids,
                                    uint32_t* scan_ids,
                                    uint32_t* tofs,
                                    uint32_t* intensities,
                                    double* mzs,
                                    double* inv_ion_mobilities,
                                    double* retention_times)
{
    extract_frames_contiguous(indexes, no_indexes, frame_ids, scan_ids, tofs, intensities,
                              mzs, inv_ion_mobilities, retention_times);
}


void TimsDataHandle::extract_frames(const uint32_t* indexes,
                                    size_t no_indexes,
                                    const PeakColumns& columns)
{
    extract_frames_contiguous(indexes, no_indexes, columns);
}


void TimsDataHandle::extract_frames_slice(uint32_t start,
                                          uint32_t end,
                                          uint32_t step,
                                          uint32_t* frame_ids,
                                          uint32_t* scan_ids,
                                          uint32_t* tofs,
                                          uint32_t* intensities,
                                          double* mzs,
                                          double* inv_ion_mobilities,
                                          double* retention_times)
{
    if(step == 0)
        throw std::runtime_error("extract_frames_slice: step must be > 0");
    std::vector<uint32_t> indexes;
    for(uint64_t ii = start; ii < end; ii += step)
        indexes.push_back(ii);
    extract_frames_contiguous(indexes.data(), indexes.size(), frame_ids, scan_ids, tofs, intensities,
                              mzs, inv_ion_mobilities, retention_times);
}


namespace {

template<typename T> T* offset_or_null(T* ptr, size_t offset) { return ptr ? ptr + offset : nullptr; }

template<typename T> T* element_or_null(T* const * ptrs, size_t index) { return ptrs ? ptrs[index] : nullptr; }

template<typename T> void copy_column(const T* from, T* to, size_t size)
{
    if(from != nullptr && to != nullptr && from != to)
        std::copy(from, from + size, to);
}

template<typename T> void use_buffer_if_missing(T*& buffer, T* candidate)
{
    if(buffer == nullptr)
        buffer = candidate;
}

// Whether extracting into `outputs` calls Bruker's library, i.e. m/z or inverse ion
// mobility is requested and converted by Bruker's library without a lookup table.
bool extraction_calls_bruker(const TimsDataHandle& tdh, const std::vector<TimsDataHandle::FrameOutput>& outputs)
{
    bool wants_mzs = false, wants_inv_ion_mobilities = false;
    for(const auto& out : outputs)
    {
        wants_mzs = wants_mzs || out.mzs != nullptr;
        wants_inv_ion_mobilities = wants_inv_ion_mobilities || out.inv_ion_mobilities != nullptr;
    }
    const auto* mz_converter = dynamic_cast<const BrukerTof2MzConverter*>(tdh.tof2mz_converter.get());
    const auto* im_converter = dynamic_cast<const BrukerScan2InvIonMobilityConverter*>(tdh.scan2inv_ion_mobility_converter.get());
    return (wants_mzs && mz_converter != nullptr && !mz_converter->uses_lookup_table())
        || (wants_inv_ion_mobilities && im_converter != nullptr && !im_converter->uses_lookup_table());
}

} // anonymous namespace


void TimsDataHandle::extract_frames_contiguous(const uint32_t* indexes,
                                               size_t no_indexes,
                                               uint32_t* frame_ids,
                                               uint32_t* scan_ids,
                                               uint32_t* tofs,
                                               uint32_t* intensities,
                                               double* mzs,
                                               double* inv_ion_mobilities,
                                               double* retention_times)
{
    extract_frames_contiguous(indexes, no_indexes,
                              PeakColumns{frame_ids, scan_ids, tofs, intensities, mzs, inv_ion_mobilities, retention_times});
}

void TimsDataHandle::extract_frames_contiguous(const uint32_t* indexes,
                                               size_t no_indexes,
                                               const PeakColumns& c)
{
    // Each frame's peaks start where the previous frame's end.
    std::vector<FrameOutput> outputs(no_indexes);
    size_t offset = 0;
    for(size_t ii = 0; ii < no_indexes; ii++)
    {
        outputs[ii] = FrameOutput{
            offset_or_null(c.frame_ids, offset),
            offset_or_null(c.scan_ids, offset),
            offset_or_null(c.tofs, offset),
            offset_or_null(c.intensities, offset),
            offset_or_null(c.mzs, offset),
            offset_or_null(c.inv_ion_mobilities, offset),
            offset_or_null(c.retention_times, offset),
            offset_or_null(c.raw_intensities, offset)};
        offset += frame_descs.at(indexes[ii]).num_peaks;
    }
    // Large columns get transparent huge pages where they pay (huge_pages.h), which
    // depends on the number of threads: settled inside decode_frames().
    const size_t total = offset;
    auto prepare = [&](size_t n_threads) {
        prepare_output_columns({{c.frame_ids, total * sizeof(uint32_t)},
                                {c.scan_ids, total * sizeof(uint32_t)},
                                {c.tofs, total * sizeof(uint32_t)},
                                {c.intensities, total * sizeof(uint32_t)},
                                {c.raw_intensities, total * sizeof(uint32_t)},
                                {c.mzs, total * sizeof(double)},
                                {c.inv_ion_mobilities, total * sizeof(double)},
                                {c.retention_times, total * sizeof(double)}},
                               n_threads);
    };
    decode_frames(indexes, no_indexes, outputs, prepare);
}


namespace {

// Whether the page holding p is in memory. Streaming stores pay off for memory
// written before (an ordinary store first reads the line from RAM), and lose
// on memory touched for the first time (the kernel zeroes a new page through
// the caches, where an ordinary store then finds it).
bool page_resident(const void* p)
{
#if defined(OPENTIMS_UNIX)
    static const long page = sysconf(_SC_PAGESIZE);
    if(page <= 0)
        return false;
    void* start = reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(p) & ~std::uintptr_t(page - 1));
#if defined(__APPLE__)
    char vec = 0;
#else
    unsigned char vec = 0;
#endif
    return mincore(start, size_t(page), &vec) == 0 && (vec & 1) != 0;
#else
    (void)p;
    return false;   // not checked: no streaming
#endif
}

} // anonymous namespace

void TimsDataHandle::decode_frames(const uint32_t* indexes,
                                   size_t no_indexes,
                                   const std::vector<FrameOutput>& outputs)
{
    decode_frames(indexes, no_indexes, outputs, std::function<void(size_t)>());
}

void TimsDataHandle::decode_frames(const uint32_t* indexes,
                                   size_t no_indexes,
                                   const std::vector<FrameOutput>& outputs,
                                   const std::function<void(size_t)>& before_decoding)
{
    // Decoding is a const function of the frame, so threads may decode the same
    // frame concurrently; still, decode each distinct frame only once, using the
    // first requested buffer for each column, then copy to the other requests.
    struct DecodeTask
    {
        uint32_t frame_id;
        FrameOutput output;
    };
    std::vector<DecodeTask> to_decode;
    std::vector<std::pair<size_t, size_t>> repeats;  // (request, task holding its data)
    std::unordered_map<uint32_t, size_t> first_task;
    first_task.reserve(no_indexes);
    for(size_t ii = 0; ii < no_indexes; ii++)
    {
        auto [it, is_first] = first_task.emplace(indexes[ii], to_decode.size());
        if(is_first)
            to_decode.push_back(DecodeTask{indexes[ii], outputs[ii]});
        else
        {
            repeats.emplace_back(ii, it->second);
            FrameOutput& out = to_decode[it->second].output;
            const FrameOutput& requested = outputs[ii];
            use_buffer_if_missing(out.frame_ids, requested.frame_ids);
            use_buffer_if_missing(out.scan_ids, requested.scan_ids);
            use_buffer_if_missing(out.tofs, requested.tofs);
            use_buffer_if_missing(out.intensities, requested.intensities);
            use_buffer_if_missing(out.raw_intensities, requested.raw_intensities);
            use_buffer_if_missing(out.mzs, requested.mzs);
            use_buffer_if_missing(out.inv_ion_mobilities, requested.inv_ion_mobilities);
            use_buffer_if_missing(out.retention_times, requested.retention_times);
        }
    }

    // Restore converter threading on every exit, after any workers have joined.
    struct RestoreConverterThreading
    {
        ~RestoreConverterThreading() { ThreadingManager::get_instance().set_converter_threading(); }
    } restore_threading;

    // With Bruker's library, shared threading leaves most threads to the library itself;
    // that only pays off when the extraction actually calls it.
    if(extraction_calls_bruker(*this, outputs))
        ThreadingManager::get_instance().set_shared_threading();
    else
        ThreadingManager::get_instance().set_opentims_threading();
    const size_t n_threads = (std::min)(ThreadingManager::get_instance().get_no_opentims_threads(), to_decode.size());
    if(before_decoding)
        before_decoding((std::max)(n_threads, size_t(1)));

    // Outputs far larger than the caches are written with stores that bypass
    // them: an ordinary store first reads the line it writes from memory.
    size_t out_bytes = 0;
    for(const auto& task : to_decode)
    {
        const FrameOutput& o = task.output;
        const size_t per_peak = 4 * ((o.frame_ids != nullptr) + (o.scan_ids != nullptr) + (o.tofs != nullptr) + (o.intensities != nullptr)
                                     + (o.raw_intensities != nullptr))
                              + 8 * ((o.mzs != nullptr) + (o.inv_ion_mobilities != nullptr) + (o.retention_times != nullptr));
        out_bytes += per_peak * frame_descs.at(task.frame_id).num_peaks;
    }
    bool stream = false;
    if(!to_decode.empty() && out_bytes >= opentims_simd::stream_min_bytes())
    {
        // Sample the outputs' pages, spread over the frames.
        const size_t samples = (std::min)(to_decode.size(), size_t(32));
        size_t resident = 0, checked = 0;
        for(size_t i = 0; i < samples; i++)
        {
            const FrameOutput& o = to_decode[i * to_decode.size() / samples].output;
            for(const void* p : {static_cast<const void*>(o.frame_ids), static_cast<const void*>(o.scan_ids),
                                 static_cast<const void*>(o.tofs), static_cast<const void*>(o.intensities),
                                 static_cast<const void*>(o.mzs), static_cast<const void*>(o.inv_ion_mobilities),
                                 static_cast<const void*>(o.retention_times), static_cast<const void*>(o.raw_intensities)})
                if(p != nullptr)
                {
                    checked++;
                    resident += page_resident(p);
                }
        }
        stream = checked > 0 && 4 * resident >= 3 * checked;
    }

    auto frame_has_peaks = [](const TimsFrame& frame)
    {
        if(frame.num_peaks == 0)
            return false;
        if(frame.num_scans == 0)
            throw_corrupted_frame(frame.id, "has peaks, but no scans");
        return true;
    };
    auto decode_into = [](const TimsFrame& frame, const TimsFrame::DecompressedView& data,
                          const FrameOutput& out, bool streaming)
    {
        frame.decode(data, out, streaming);
    };

    if(n_threads <= 1)
    {
        ThreadingManager::get_instance().set_converter_threading();
        // The handle's scratch, unless another thread is using it: then scratch of our
        // own, rather than waiting (see scratch_mutex).
        std::unique_lock<std::mutex> scratch(scratch_mutex, std::try_to_lock);
        char* buffer = decompression_buffer.get();
        ZSTD_DCtx* ctx = zstd_dctx.get();
        std::unique_ptr<char[]> own_buffer;
        std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> own_ctx(nullptr, &ZSTD_freeDCtx);
        if(!scratch.owns_lock())
        {
            own_buffer.reset(new char[decomp_buffer_size]);  // not zeroed: decompression writes it
            own_ctx.reset(ZSTD_createDCtx());
            if(!own_ctx)
                throw std::bad_alloc();
            buffer = own_buffer.get();
            ctx = own_ctx.get();
        }
        // Uses data cached by TimsFrame::decompress(), if any.
        for(const auto& task : to_decode)
        {
            const TimsFrame& frame = frame_descs.at(task.frame_id);
            if(!frame_has_peaks(frame))
                continue;
            decode_into(frame, frame.cached.bytes0 != nullptr ? frame.cached
                                   : frame.decompress_into(buffer, ctx),
                        task.output, stream);
        }
    }
    else
    {
        std::vector<uint32_t> ids;
        ids.reserve(to_decode.size());
        for(const auto& task : to_decode)
            ids.push_back(task.frame_id);
        run_on_frames(ids.data(), ids.size(), n_threads,
            [&](size_t k, size_t /* worker */, const TimsFrame& frame, char* buffer, ZSTD_DCtx* ctx)
            {
                if(frame_has_peaks(frame))
                    decode_into(frame, frame.decompress_into(buffer, ctx), to_decode[k].output, stream);
            });
    }

    for(const auto& [request, source] : repeats)
    {
        const size_t size = frame_descs.at(indexes[request]).num_peaks;
        const FrameOutput& from = to_decode[source].output;
        const FrameOutput& to = outputs[request];
        copy_column(from.frame_ids, to.frame_ids, size);
        copy_column(from.scan_ids, to.scan_ids, size);
        copy_column(from.tofs, to.tofs, size);
        copy_column(from.intensities, to.intensities, size);
        copy_column(from.raw_intensities, to.raw_intensities, size);
        copy_column(from.mzs, to.mzs, size);
        copy_column(from.inv_ion_mobilities, to.inv_ion_mobilities, size);
        copy_column(from.retention_times, to.retention_times, size);
    }
}



void TimsDataHandle::run_on_frames(const uint32_t* indexes,
                                   size_t no_indexes,
                                   size_t n_threads,
                                   const std::function<void(size_t, size_t, const TimsFrame&, char*, ZSTD_DCtx*)>& visit,
                                   const std::function<void(size_t)>& before_visiting)
{
    n_threads = (std::max)((std::min)(n_threads, no_indexes), size_t(1));
    if(before_visiting)
        before_visiting(n_threads);
    if(n_threads == 1)
    {
        if(no_indexes == 0)
            return;
        std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> zstd(ZSTD_createDCtx(), &ZSTD_freeDCtx);
        if(!zstd)
            throw std::bad_alloc();
        std::unique_ptr<char[]> decomp_buffer(new char[decomp_buffer_size]);  // not zeroed: decompression writes it
        for(size_t k = 0; k < no_indexes; k++)
            visit(k, 0, frame_descs.at(indexes[k]), decomp_buffer.get(), zstd.get());
        return;
    }

    std::atomic<size_t> next_task(0);
    std::atomic<bool> failed(false);
    enum class DecodeError { none, standard, allocation, unknown };
    DecodeError first_error = DecodeError::none;
    std::string error_message;
    std::mutex error_mutex;

    // Called from a catch handler, on the thread that caught the exception.
    // R can load both libc++ and libstdc++; their exception_ptr machinery
    // can then resolve to incompatible runtimes. Transfer diagnostic data
    // instead, and create a fresh exception on the calling thread.
    auto record_error = [&]()
    {
        std::lock_guard<std::mutex> lock(error_mutex);
        if(first_error != DecodeError::none)
            return;
        first_error = DecodeError::unknown;
        failed = true;
        try
        {
            throw;
        }
        catch(const std::bad_alloc&)
        {
            first_error = DecodeError::allocation;
        }
        catch(const std::exception& error)
        {
            try
            {
                error_message = error.what();
                first_error = DecodeError::standard;
            }
            catch(const std::bad_alloc&)
            {
                first_error = DecodeError::allocation;
            }
            catch(...)
            {
                // Keep the unknown-error fallback if copying fails.
            }
        }
        catch(...)
        {
            // Non-standard exceptions still report failure to the caller.
        }
    };

    auto worker = [&](size_t worker_index)
    {
        try
        {
            std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> zstd(ZSTD_createDCtx(), &ZSTD_freeDCtx);
            if(!zstd)
                throw std::bad_alloc();
            // Not zeroed: decompression writes it. Zeroing a buffer for the largest
            // frame, per thread and call, cost more than decoding a few small frames.
            std::unique_ptr<char[]> decomp_buffer(new char[decomp_buffer_size]);
            while(!failed)
            {
                const size_t task = next_task.fetch_add(1);
                if(task >= no_indexes)
                    break;
                visit(task, worker_index, frame_descs.at(indexes[task]), decomp_buffer.get(), zstd.get());
            }
        }
        catch(...)
        {
            record_error();
        }
    };

    std::vector<std::thread> threads;
    try
    {
        for(size_t ii = 0; ii < n_threads; ii++)
            threads.emplace_back(worker, ii);
    }
    catch(...)
    {
        // Could not start a thread: stop the running ones before reporting.
        record_error();
    }
    for(auto& th : threads)
        th.join();

    if(first_error == DecodeError::allocation)
        throw std::bad_alloc();
    if(first_error == DecodeError::standard)
        throw std::runtime_error(error_message);
    if(first_error == DecodeError::unknown)
        throw std::runtime_error("Unknown exception while processing frames");
}

void TimsDataHandle::for_each_frame(const uint32_t* indexes,
                                    size_t no_indexes,
                                    const std::function<void(size_t, size_t, const TimsFrame&, char*, ZSTD_DCtx*)>& visit,
                                    const std::function<void(size_t)>& before_visiting)
{
    // Restore converter threading on every exit, after any workers have joined.
    struct RestoreConverterThreading
    {
        ~RestoreConverterThreading() { ThreadingManager::get_instance().set_converter_threading(); }
    } restore_threading;
    ThreadingManager::get_instance().set_opentims_threading();
    run_on_frames(indexes, no_indexes, ThreadingManager::get_instance().get_no_opentims_threads(), visit, before_visiting);
}

namespace
{

// The index of the first of the n sorted values not below key (std::lower_bound),
// without branches: which half to keep is unpredictable, and a mispredicted
// branch per step cost more than the whole step. GCC makes the conditional a
// cmov by itself; Clang turns it back into a branch unless told it cannot be
// predicted.
inline size_t first_not_below(const uint32_t* a, size_t n, int64_t key)
{
    if(n == 0)
        return 0;
    const uint32_t* base = a;
    while(n > 1)
    {
        const size_t half = n / 2;
#if defined(__clang__)
        base = __builtin_unpredictable(int64_t(base[half]) < key) ? base + half : base;
#else
        base = int64_t(base[half]) < key ? base + half : base;
#endif
        n -= half;
    }
    return size_t(base - a) + size_t(int64_t(*base) < key);
}

} // anonymous namespace

void TimsDataHandle::sum_intensity_in_tof_ranges(const uint32_t* frame_ids,
                                                 size_t no_frames,
                                                 const int64_t* tof_start,
                                                 const int64_t* tof_stop,
                                                 size_t n_regions,
                                                 size_t n_scans,
                                                 uint64_t min_intensity,
                                                 uint64_t* result)
{
    for(size_t k = 0; k < no_frames; k++)
    {
        const TimsFrame& frame = frame_descs.at(frame_ids[k]);
        if(frame.num_peaks > 0 && frame.num_scans > n_scans)
            throw std::invalid_argument("sum_intensity_in_tof_ranges: frame " + std::to_string(frame.id) + " has "
                + std::to_string(frame.num_scans) + " scans, but the ranges cover only " + std::to_string(n_scans));
    }
    std::fill(result, result + no_frames * n_regions * 2, uint64_t(0));
    if(n_regions == 0)
        return;

    // The keys scan by scan: [start, stop) of region 0, of region 1, ... Given
    // region by region, one scan's keys are a cache line each.
    const size_t K = 2 * n_regions;
    std::vector<int64_t> scan_keys(n_scans * K);
    for(size_t g = 0; g < n_regions; g++)
        for(size_t sc = 0; sc < n_scans; sc++)
        {
            scan_keys[sc * K + 2 * g]     = tof_start[g * n_scans + sc];
            scan_keys[sc * K + 2 * g + 1] = tof_stop[g * n_scans + sc];
        }

    // A window of peaks per worker thread, reused across frames: decoded a chunk at
    // a time, so that it stays in the caches. A scan not finished at the end of a
    // chunk moves to the window's start and the next chunk is decoded behind it; the
    // window grows only for scans longer than it.
    constexpr uint32_t chunk = 4096;
    struct Window
    {
        size_t capacity = 0;
        std::unique_ptr<uint32_t[]> tofs, intensities;
        std::unique_ptr<uint64_t[]> all, kept;
        std::vector<uint32_t> found;   // per key, the first peak not below it
        uint32_t run_scans[chunk], run_lengths[chunk];

        void reserve(size_t want, size_t keep)
        {
            if(want <= capacity)
                return;
            const size_t cap = (std::max)(want, 2 * capacity);
            std::unique_ptr<uint32_t[]> t(new uint32_t[cap]), v(new uint32_t[cap]);  // not zeroed
            if(keep > 0)
            {
                std::memcpy(t.get(), tofs.get(), keep * sizeof(uint32_t));
                std::memcpy(v.get(), intensities.get(), keep * sizeof(uint32_t));
            }
            tofs = std::move(t);
            intensities = std::move(v);
            all.reset(new uint64_t[cap + 1]);
            kept.reset(new uint64_t[cap + 1]);
            capacity = cap;
        }
    };
    std::vector<std::unique_ptr<Window>> windows;

    for_each_frame(frame_ids, no_frames,
        [&](size_t k, size_t worker, const TimsFrame& frame, char* buffer, ZSTD_DCtx* ctx)
        {
            // Within a scan, TOFs increase (deltas are positive), so a region's
            // peaks in a scan are a contiguous run: with running sums of the
            // scan's intensities, two binary searches and a difference, however
            // many peaks; and where regions hold few of the scan's peaks, summing
            // those directly beats the running sums over the whole scan. Scans where
            // searching costs more than visiting each peak for each region (few
            // regions, few peaks), and scans whose TOFs do not increase (corrupt
            // data), are summed peak by peak.
            std::vector<uint64_t> sums(2 * n_regions, 0);
            const uint32_t n = frame.num_peaks;
            if(n > 0)
            {
                std::unique_ptr<Window>& window = windows[worker];
                if(!window)
                    window.reset(new Window());
                Window& w = *window;
                w.reserve(2 * chunk, 0);
                if(w.found.size() < K)
                    w.found.resize(K);

                // Adds the peaks [b, e) of the window, all of scan `scan`, to the sums.
                auto sum_scan = [&](uint32_t scan, uint32_t b, uint32_t e)
                {
                    uint32_t* const tofs = w.tofs.get();
                    const uint32_t* const intensities = w.intensities.get();
                    uint64_t* const all = w.all.get();
                    uint64_t* const kept = w.kept.get();
                    const uint32_t len = e - b;
                    const int64_t* keys = scan_keys.data() + scan * K;

                    // Peak by peak costs len * n_regions; the search, a pass over
                    // the peaks plus about log2(len) + 2 steps per key.
                    uint32_t log2_len = 0;
                    while((uint32_t(1) << log2_len) < len)
                        log2_len++;
                    bool search = uint64_t(len) * n_regions > len / 2 + K * (uint64_t(log2_len) + 2);
                    if(search)
                    {
                        bool sorted = true;
                        for(uint32_t i = b + 1; i < e; i++)
                            sorted &= tofs[i - 1] <= tofs[i];
                        search = sorted;
                    }
                    if(!search)
                    {
                        for(size_t g = 0; g < n_regions; g++)
                        {
                            const int64_t lo_key = keys[2 * g];
                            const int64_t hi_key = keys[2 * g + 1];
                            uint64_t s_kept = 0, s_all = 0;
                            for(uint32_t i = b; i < e; i++)
                            {
                                const int64_t t = tofs[i];
                                const uint64_t v = intensities[i];
                                const uint64_t inside = uint64_t(t >= lo_key) & uint64_t(t < hi_key);
                                s_all  += inside * v;
                                s_kept += inside * uint64_t(v >= min_intensity) * v;
                            }
                            sums[2*g]     += s_kept;
                            sums[2*g + 1] += s_all;
                        }
                        return;
                    }

                    uint32_t* const found = w.found.data();
                    for(size_t q = 0; q < K; q++)
                        found[q] = uint32_t(first_not_below(tofs + b, len, keys[q]));
                    uint64_t inside = 0;
                    for(size_t g = 0; g < n_regions; g++)
                        if(keys[2 * g + 1] > keys[2 * g])
                            inside += found[2 * g + 1] - found[2 * g];
                    if(inside > len)
                    {
                        // Wide regions: running sums, all[i + 1] - all[b] being the
                        // sum of the scan's intensities up to i (kept[]: those at or
                        // above min_intensity), and one difference per region.
                        all[b] = kept[b] = 0;
                        for(uint32_t i = b; i < e; i++)
                        {
                            const uint64_t v = intensities[i];
                            all[i + 1] = all[i] + v;
                            kept[i + 1] = kept[i] + (v >= min_intensity ? v : 0);
                        }
                        for(size_t g = 0; g < n_regions; g++)
                        {
                            if(keys[2 * g + 1] <= keys[2 * g])
                                continue;
                            const size_t lo = b + found[2 * g], hi = b + found[2 * g + 1];
                            sums[2*g]     += kept[hi] - kept[lo];
                            sums[2*g + 1] += all[hi] - all[lo];
                        }
                    }
                    else
                        for(size_t g = 0; g < n_regions; g++)
                        {
                            if(keys[2 * g + 1] <= keys[2 * g])
                                continue;
                            uint64_t s_kept = 0, s_all = 0;
                            for(uint32_t i = b + found[2 * g]; i < b + found[2 * g + 1]; i++)
                            {
                                const uint64_t v = intensities[i];
                                s_all += v;
                                s_kept += v >= min_intensity ? v : 0;
                            }
                            sums[2*g]     += s_kept;
                            sums[2*g + 1] += s_all;
                        }
                };

                const TimsFrame::DecompressedView data = frame.decompress_into(buffer, ctx);
                TimsFrame::PeakCursor cursor;
                TimsFrame::ScanRuns runs{w.run_scans, w.run_lengths, 0};
                uint32_t pending = 0;   // peaks of an unfinished scan at the window's start
                while(cursor.peak < n)
                {
                    const uint32_t m = (std::min)(chunk, n - cursor.peak);
                    w.reserve(size_t(pending) + m, pending);
                    frame.decode_run(data, cursor, nullptr, w.tofs.get() + pending, w.intensities.get() + pending, m, &runs);
                    uint32_t b = 0;
                    uint32_t carried = 0;
                    for(uint32_t r = 0; r < runs.count; r++)
                    {
                        // The first run continues the unfinished scan, if any.
                        const uint32_t e = b + runs.lengths[r] + (r == 0 ? pending : 0);
                        if(r + 1 == runs.count && cursor.left > 0)
                        {
                            // Not finished: keep it for the next chunk.
                            if(b > 0)
                            {
                                std::memmove(w.tofs.get(), w.tofs.get() + b, (e - b) * sizeof(uint32_t));
                                std::memmove(w.intensities.get(), w.intensities.get() + b, (e - b) * sizeof(uint32_t));
                            }
                            carried = e - b;
                            break;
                        }
                        sum_scan(runs.scans[r], b, e);
                        b = e;
                    }
                    pending = carried;
                }
            }
            std::copy(sums.begin(), sums.end(), result + k * n_regions * 2);
        },
        [&](size_t n_workers) { windows.resize(n_workers); });
}

size_t TimsDataHandle::max_peaks_in_frame()
{
    size_t ret = 0;
    for(auto it = frame_descs.begin(); it != frame_descs.end(); it++)
        if(it->second.num_peaks > ret)
            ret = it->second.num_peaks;
    return ret;
}

void TimsDataHandle::allocate_buffers()
{
    size_t size = max_peaks_in_frame();
    _scan_ids_buffer = std::make_unique<uint32_t[]>(size);
    _tofs_buffer = std::make_unique<uint32_t[]>(size);
    _intensities_buffer = std::make_unique<uint32_t[]>(size);
}

void TimsDataHandle::free_buffers()
{
    _scan_ids_buffer = nullptr;
    _tofs_buffer = nullptr;
    _intensities_buffer = nullptr;
}

size_t TimsDataHandle::expose_frame(size_t frame_no)
{
    ensure_buffers_allocated();
    TimsFrame& frame = get_frame(frame_no);
    frame.save_to_buffs(nullptr, _scan_ids_buffer.get(), _tofs_buffer.get(), _intensities_buffer.get(), nullptr, nullptr, nullptr, zstd_dctx.get());
    return frame.num_peaks;
}

void TimsDataHandle::extract_frames(const std::vector<uint32_t>& indexes,
                                    uint32_t* const * frame_ids,
                                    uint32_t* const * scan_ids,
                                    uint32_t* const * tofs,
                                    uint32_t* const * intensities,
                                    double* const * mzs,
                                    double* const * inv_ion_mobilities,
                                    double* const * retention_times)
{
    std::vector<FrameOutput> outputs(indexes.size());
    for(size_t ii = 0; ii < indexes.size(); ii++)
        outputs[ii] = FrameOutput{
            element_or_null(frame_ids, ii),
            element_or_null(scan_ids, ii),
            element_or_null(tofs, ii),
            element_or_null(intensities, ii),
            element_or_null(mzs, ii),
            element_or_null(inv_ion_mobilities, ii),
            element_or_null(retention_times, ii)};
    decode_frames(indexes.data(), indexes.size(), outputs);
}


void TimsDataHandle::per_frame_TIC(uint32_t* result)
{
    if(frame_descs.empty())
        return;
    std::fill(result, result + (size_t(_max_frame_id) - _min_frame_id + 1), uint32_t(0));

    const size_t m_peaks_in_frame = max_peaks_in_frame();
    if(m_peaks_in_frame == 0)
        return;
    std::unique_ptr<uint32_t[]> intensities = std::make_unique<uint32_t[]>(m_peaks_in_frame);
    // Scratch of its own, not the handle's, so that other threads may use the handle meanwhile.
    std::unique_ptr<char[]> buffer(new char[decomp_buffer_size]);  // not zeroed: decompression writes it
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), &ZSTD_freeDCtx);
    if(!ctx)
        throw std::bad_alloc();

    for(auto it = frame_descs.begin(); it != frame_descs.end(); it++)
    {
        it->second.save_to_buffs(nullptr, nullptr, nullptr, intensities.get(), nullptr, nullptr, nullptr, buffer.get(), ctx.get());
        uint32_t acc = 0;
        const size_t n_peaks = it->second.num_peaks;
        for(size_t ii = 0; ii < n_peaks; ii++)
            acc += intensities[ii];
        result[it->first - _min_frame_id] = acc;
    }
}
