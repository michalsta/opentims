// OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
// Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
//
// Licensed under the MIT License. See LICENCE file in the project root for details.

//! Raw declarations of the C ABI in `csrc/opentims_capi.cpp`.

use std::os::raw::{c_char, c_int, c_void};

#[repr(C)]
pub struct OtHandle {
    _private: [u8; 0],
}

#[repr(C)]
pub struct OtWorkspace {
    _private: [u8; 0],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct OtFrameInfo {
    pub id: u32,
    pub num_scans: u32,
    pub num_peaks: u32,
    pub msms_type: u32,
    pub intensity_correction: f64,
    pub time: f64,
}

pub type OtPeakVisitor =
    unsafe extern "C" fn(ctx: *mut c_void, scan: u32, tof: u32, intensity: u32) -> c_int;

pub const OT_CONVERSION_DEFAULT: c_int = 0;
pub const OT_CONVERSION_BRUKER: c_int = 1;
pub const OT_CONVERSION_OPENSOURCE: c_int = 2;
pub const OT_CONVERSION_NONE: c_int = 3;

extern "C" {
    pub fn ot_free_error(err: *mut c_char);

    pub fn ot_setup_opensource(err: *mut *mut c_char) -> c_int;
    pub fn ot_setup_bruker(path: *const c_char, err: *mut *mut c_char) -> c_int;
    pub fn ot_bruker_initialized() -> c_int;
    pub fn ot_set_num_threads(n: usize, err: *mut *mut c_char) -> c_int;

    pub fn ot_open(
        path: *const c_char,
        pcs: c_int,
        conversion: c_int,
        err: *mut *mut c_char,
    ) -> *mut OtHandle;
    pub fn ot_close(h: *mut OtHandle);

    pub fn ot_min_frame_id(h: *mut OtHandle) -> u32;
    pub fn ot_max_frame_id(h: *mut OtHandle) -> u32;
    pub fn ot_has_frame(h: *mut OtHandle, id: u32) -> c_int;
    pub fn ot_no_frames(h: *mut OtHandle) -> usize;
    pub fn ot_no_peaks_total(h: *mut OtHandle) -> usize;
    pub fn ot_max_peaks_in_frame(h: *mut OtHandle) -> usize;
    pub fn ot_frame_infos(h: *mut OtHandle, out: *mut OtFrameInfo);
    pub fn ot_frame_info(h: *mut OtHandle, id: u32, out: *mut OtFrameInfo) -> c_int;

    pub fn ot_no_peaks_in_frames(
        h: *mut OtHandle,
        ids: *const u32,
        n: usize,
        err: *mut *mut c_char,
    ) -> usize;
    pub fn ot_no_peaks_in_slice(
        h: *mut OtHandle,
        start: u32,
        end: u32,
        step: u32,
        err: *mut *mut c_char,
    ) -> usize;

    pub fn ot_extract_frames(
        h: *mut OtHandle,
        ids: *const u32,
        n: usize,
        frame_ids: *mut u32,
        scan_ids: *mut u32,
        tofs: *mut u32,
        intensities: *mut u32,
        mzs: *mut f64,
        inv_ion_mobilities: *mut f64,
        retention_times: *mut f64,
        raw_intensities: *mut u32,
        err: *mut *mut c_char,
    ) -> c_int;

    pub fn ot_per_frame_tic(h: *mut OtHandle, out: *mut u32, err: *mut *mut c_char) -> c_int;

    pub fn ot_sum_intensity_in_tof_ranges(
        h: *mut OtHandle,
        frame_ids: *const u32,
        n_frames: usize,
        tof_start: *const i64,
        tof_stop: *const i64,
        n_regions: usize,
        n_scans: usize,
        min_intensity: u64,
        result: *mut u64,
        err: *mut *mut c_char,
    ) -> c_int;

    pub fn ot_tof_to_mz(
        h: *mut OtHandle,
        frame_id: u32,
        tofs: *const u32,
        mzs: *mut f64,
        n: usize,
        err: *mut *mut c_char,
    ) -> c_int;
    pub fn ot_mz_to_tof(
        h: *mut OtHandle,
        frame_id: u32,
        mzs: *const f64,
        tofs: *mut u32,
        n: usize,
        err: *mut *mut c_char,
    ) -> c_int;
    pub fn ot_scan_to_inv_mobility(
        h: *mut OtHandle,
        frame_id: u32,
        scans: *const u32,
        out: *mut f64,
        n: usize,
        err: *mut *mut c_char,
    ) -> c_int;
    pub fn ot_inv_mobility_to_scan(
        h: *mut OtHandle,
        frame_id: u32,
        ims: *const f64,
        scans: *mut u32,
        n: usize,
        err: *mut *mut c_char,
    ) -> c_int;

    pub fn ot_set_mz_lookup_frame(
        h: *mut OtHandle,
        has_frame: c_int,
        frame: u32,
        err: *mut *mut c_char,
    ) -> c_int;
    pub fn ot_set_inv_ion_mobility_lookup_frame(
        h: *mut OtHandle,
        has_frame: c_int,
        frame: u32,
        err: *mut *mut c_char,
    ) -> c_int;

    pub fn ot_for_each_peak(
        h: *mut OtHandle,
        frame_id: u32,
        visit: OtPeakVisitor,
        ctx: *mut c_void,
        err: *mut *mut c_char,
    ) -> c_int;

    pub fn ot_workspace_new(err: *mut *mut c_char) -> *mut OtWorkspace;
    pub fn ot_workspace_free(w: *mut OtWorkspace);
    pub fn ot_extract_frames_ws(
        h: *mut OtHandle,
        ws: *mut OtWorkspace,
        ids: *const u32,
        n: usize,
        frame_ids: *mut u32,
        scan_ids: *mut u32,
        tofs: *mut u32,
        intensities: *mut u32,
        mzs: *mut f64,
        inv_ion_mobilities: *mut f64,
        retention_times: *mut f64,
        raw_intensities: *mut u32,
        err: *mut *mut c_char,
    ) -> c_int;
    pub fn ot_for_each_peak_ws(
        h: *mut OtHandle,
        ws: *mut OtWorkspace,
        frame_id: u32,
        visit: OtPeakVisitor,
        ctx: *mut c_void,
        err: *mut *mut c_char,
    ) -> c_int;
}
