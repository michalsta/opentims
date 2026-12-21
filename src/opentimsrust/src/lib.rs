// OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
// Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
//
// Licensed under the MIT License. See LICENCE file in the project root for details.

//! Rust bindings to [OpenTIMS](https://github.com/michalsta/opentims), an open-source
//! reader for Bruker timsTOF data: `.d` folders holding `analysis.tdf` (an SQLite
//! database of metadata) and `analysis.tdf_bin` (zstd-compressed frame data).
//!
//! The C++ core is compiled into the crate; SQLite and zstd come from the
//! `libsqlite3-sys` and `zstd-sys` crates.
//!
//! ```no_run
//! use opentimsrust::{Columns, OpenTims};
//!
//! let ot = OpenTims::open("sample.d")?;
//! let peaks = ot.query(&[1, 2, 3], Columns::ALL)?;
//! for i in 0..peaks.len() {
//!     println!("{} {} {} {}", peaks.frame[i], peaks.scan[i], peaks.mz[i], peaks.intensity[i]);
//! }
//! # Ok::<(), opentimsrust::Error>(())
//! ```
//!
//! # Conversion of TOF and scan indices
//!
//! m/z and inverse ion mobility are computed by converters: either the built-in
//! open-source approximations, or Bruker's proprietary `timsdata` library, loaded at
//! runtime with [`setup_bruker`]. Unless [`setup_bruker`] or [`setup_opensource`] was
//! called before, handles opened with [`Conversion::Default`] use the open-source ones.
//!
//! # Threads
//!
//! Extraction runs on a pool of worker threads, sized with [`set_num_threads`]
//! (default: all hardware threads). An [`OpenTims`] handle is `Send` and `Sync`: one
//! handle may be shared by several threads, which may all extract from it at once.
//!
//! To decode on threads of your own (rayon, a pipeline over frames...), give each
//! thread a [`Workspace`] and use [`OpenTims::extract_into_with`] or
//! [`OpenTims::for_each_peak_with`]: they decode on the calling thread, reusing the
//! workspace's buffer and zstd context from call to call.
//!
//! ```no_run
//! use opentimsrust::{OpenTims, PeakBuffers, Workspace};
//!
//! let ot = OpenTims::open("sample.d")?;
//! let ids: Vec<u32> = ot.frames().iter().map(|f| f.id).collect();
//! let cap = ot.max_peaks_in_frame();
//! std::thread::scope(|s| {
//!     for t in 0..4 {
//!         let (ot, ids) = (&ot, &ids);
//!         s.spawn(move || -> opentimsrust::Result<()> {
//!             let mut ws = Workspace::new()?;
//!             let (mut tof, mut intensity) = (vec![0; cap], vec![0; cap]);
//!             for &id in ids.iter().skip(t).step_by(4) {
//!                 let n = ot.extract_into_with(&mut ws, &[id], PeakBuffers {
//!                     tof: Some(&mut tof),
//!                     intensity: Some(&mut intensity),
//!                     ..Default::default()
//!                 })?;
//!                 // tof[..n], intensity[..n]
//!             }
//!             Ok(())
//!         });
//!     }
//! });
//! # Ok::<(), opentimsrust::Error>(())
//! ```

use std::ffi::{CStr, CString};
use std::fmt;
use std::ops::{BitOr, BitOrAssign, ControlFlow};
use std::os::raw::{c_char, c_int, c_void};
use std::panic::{catch_unwind, resume_unwind, AssertUnwindSafe};
use std::path::{Path, PathBuf};
use std::ptr::{self, NonNull};

// Link the libraries the C++ core calls into.
use libsqlite3_sys as _;
use zstd_sys as _;

#[doc(hidden)]
pub mod ffi;

/// Errors reported by OpenTIMS.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Error {
    /// The C++ core failed: a file that could not be opened or read, corrupted data,
    /// a frame id absent from the dataset, a failing converter...
    OpenTims(String),
    /// An argument was rejected before reaching the core.
    InvalidArgument(String),
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::OpenTims(msg) => write!(f, "opentims: {msg}"),
            Error::InvalidArgument(msg) => write!(f, "invalid argument: {msg}"),
        }
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

/// Collects the error message the C ABI reports through its `char** err` argument.
struct ErrSlot(*mut c_char);

impl ErrSlot {
    fn new() -> Self {
        ErrSlot(ptr::null_mut())
    }

    fn ptr(&mut self) -> *mut *mut c_char {
        &mut self.0
    }

    fn take(&mut self) -> Error {
        if self.0.is_null() {
            return Error::OpenTims("unknown error".into());
        }
        let msg = unsafe { CStr::from_ptr(self.0) }
            .to_string_lossy()
            .into_owned();
        unsafe { ffi::ot_free_error(self.0) };
        self.0 = ptr::null_mut();
        Error::OpenTims(msg)
    }
}

impl Drop for ErrSlot {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { ffi::ot_free_error(self.0) };
        }
    }
}

/// Calls a C ABI function returning nonzero on success.
fn check(f: impl FnOnce(*mut *mut c_char) -> c_int) -> Result<()> {
    let mut err = ErrSlot::new();
    if f(err.ptr()) != 0 {
        Ok(())
    } else {
        Err(err.take())
    }
}

fn path_to_cstring(path: &Path) -> Result<CString> {
    let s = path.to_str().ok_or_else(|| {
        Error::InvalidArgument(format!("path is not valid UTF-8: {}", path.display()))
    })?;
    CString::new(s).map_err(|_| Error::InvalidArgument(format!("path contains a NUL byte: {s:?}")))
}

/// Makes the open-source converters the default for handles opened from now on.
pub fn setup_opensource() -> Result<()> {
    check(|err| unsafe { ffi::ot_setup_opensource(err) })
}

/// Loads Bruker's `timsdata` library (`libtimsdata.so` / `timsdata.dll`) from `path`
/// and makes its converters the default for handles opened from now on.
///
/// The library is proprietary and not shipped here; the `opentims_bruker_bridge`
/// Python package carries a copy.
pub fn setup_bruker(path: impl AsRef<Path>) -> Result<()> {
    let path = path_to_cstring(path.as_ref())?;
    check(|err| unsafe { ffi::ot_setup_bruker(path.as_ptr(), err) })
}

/// Whether [`setup_bruker`] has succeeded, so that [`Conversion::Bruker`] is usable.
pub fn bruker_initialized() -> bool {
    unsafe { ffi::ot_bruker_initialized() != 0 }
}

/// Sets the number of threads extraction uses (shared with Bruker's library, if
/// loaded); 0 means all hardware threads, the default.
pub fn set_num_threads(n: usize) -> Result<()> {
    check(|err| unsafe { ffi::ot_set_num_threads(n, err) })
}

/// How Bruker's converters compensate for pressure (ignored by the open-source ones).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum PressureCompensation {
    #[default]
    None = 0,
    AnalysisGlobal = 1,
    PerFrame = 2,
    PerFrameWithMissingReference = 3,
}

/// Which converters a handle uses for m/z and inverse ion mobility.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Conversion {
    /// The global default: as set by [`setup_bruker`] / [`setup_opensource`],
    /// open-source if neither was called.
    #[default]
    Default,
    /// Bruker's library; [`setup_bruker`] must have been called.
    Bruker,
    /// The built-in open-source approximations.
    OpenSource,
    /// None: asking for m/z or inverse ion mobility fails.
    None,
}

/// The description of one frame, from the `Frames` table of `analysis.tdf`.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct FrameInfo {
    pub id: u32,
    pub num_scans: u32,
    pub num_peaks: u32,
    /// 0 for MS1 frames.
    pub msms_type: u32,
    /// The AccumulationTime correction applied to intensities.
    pub intensity_correction: f64,
    /// Retention time, in seconds.
    pub time: f64,
}

impl From<ffi::OtFrameInfo> for FrameInfo {
    fn from(f: ffi::OtFrameInfo) -> Self {
        FrameInfo {
            id: f.id,
            num_scans: f.num_scans,
            num_peaks: f.num_peaks,
            msms_type: f.msms_type,
            intensity_correction: f.intensity_correction,
            time: f.time,
        }
    }
}

/// A set of peak columns to extract.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
pub struct Columns(u8);

impl Columns {
    pub const NONE: Columns = Columns(0);
    pub const FRAME: Columns = Columns(1 << 0);
    pub const SCAN: Columns = Columns(1 << 1);
    pub const TOF: Columns = Columns(1 << 2);
    pub const INTENSITY: Columns = Columns(1 << 3);
    pub const MZ: Columns = Columns(1 << 4);
    pub const INV_ION_MOBILITY: Columns = Columns(1 << 5);
    pub const RETENTION_TIME: Columns = Columns(1 << 6);
    /// Intensities as stored: detector counts, without the correction to a 100 ms
    /// accumulation time that [`INTENSITY`](Self::INTENSITY) has. Not part of
    /// [`ALL`](Self::ALL) (as in the Python and R packages): ask for it by name.
    pub const RAW_INTENSITY: Columns = Columns(1 << 7);
    /// The columns decoded without a converter: frame, scan, tof and intensity
    /// (corrected; see [`RAW_INTENSITY`](Self::RAW_INTENSITY)).
    pub const RAW: Columns = Columns(0b0001111);
    /// Every column but [`RAW_INTENSITY`](Self::RAW_INTENSITY).
    pub const ALL: Columns = Columns(0b1111111);

    pub const fn contains(self, other: Columns) -> bool {
        self.0 & other.0 == other.0
    }

    pub const fn union(self, other: Columns) -> Columns {
        Columns(self.0 | other.0)
    }

    pub const fn is_empty(self) -> bool {
        self.0 == 0
    }
}

impl BitOr for Columns {
    type Output = Columns;
    fn bitor(self, rhs: Columns) -> Columns {
        self.union(rhs)
    }
}

impl BitOrAssign for Columns {
    fn bitor_assign(&mut self, rhs: Columns) {
        *self = self.union(rhs);
    }
}

/// Peaks, by columns: row `i` of every requested column describes peak `i`.
/// Columns that were not requested are empty.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Peaks {
    pub frame: Vec<u32>,
    pub scan: Vec<u32>,
    pub tof: Vec<u32>,
    /// Intensity, corrected to a 100 ms accumulation time.
    pub intensity: Vec<u32>,
    pub mz: Vec<f64>,
    pub inv_ion_mobility: Vec<f64>,
    /// Retention time, in seconds.
    pub retention_time: Vec<f64>,
    /// Intensity as stored, without the accumulation-time correction.
    pub raw_intensity: Vec<u32>,
    len: usize,
}

impl Peaks {
    /// The number of peaks (also when no column was requested).
    pub fn len(&self) -> usize {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }
}

/// Caller-provided output columns for [`OpenTims::extract_into`]; `None` skips a column.
/// Every column given must hold at least as many values as there are peaks.
#[derive(Debug, Default)]
pub struct PeakBuffers<'a> {
    pub frame: Option<&'a mut [u32]>,
    pub scan: Option<&'a mut [u32]>,
    pub tof: Option<&'a mut [u32]>,
    pub intensity: Option<&'a mut [u32]>,
    pub mz: Option<&'a mut [f64]>,
    pub inv_ion_mobility: Option<&'a mut [f64]>,
    pub retention_time: Option<&'a mut [f64]>,
    pub raw_intensity: Option<&'a mut [u32]>,
}

/// Options for opening a dataset.
#[derive(Debug, Clone, Copy, Default)]
pub struct OpenOptions {
    pressure_compensation: PressureCompensation,
    conversion: Conversion,
}

impl OpenOptions {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn pressure_compensation(&mut self, pcs: PressureCompensation) -> &mut Self {
        self.pressure_compensation = pcs;
        self
    }

    pub fn conversion(&mut self, conversion: Conversion) -> &mut Self {
        self.conversion = conversion;
        self
    }

    pub fn open(&self, path: impl AsRef<Path>) -> Result<OpenTims> {
        let path = path.as_ref();
        let cpath = path_to_cstring(path)?;
        let conversion = match self.conversion {
            Conversion::Default => ffi::OT_CONVERSION_DEFAULT,
            Conversion::Bruker => ffi::OT_CONVERSION_BRUKER,
            Conversion::OpenSource => ffi::OT_CONVERSION_OPENSOURCE,
            Conversion::None => ffi::OT_CONVERSION_NONE,
        };
        let mut err = ErrSlot::new();
        let raw = unsafe {
            ffi::ot_open(
                cpath.as_ptr(),
                self.pressure_compensation as c_int,
                conversion,
                err.ptr(),
            )
        };
        match NonNull::new(raw) {
            Some(raw) => Ok(OpenTims {
                raw,
                path: path.to_path_buf(),
            }),
            None => Err(err.take()),
        }
    }
}

/// An open timsTOF dataset.
pub struct OpenTims {
    raw: NonNull<ffi::OtHandle>,
    path: PathBuf,
}

// The handle owns its state; nothing ties it to the thread that opened it.
unsafe impl Send for OpenTims {}
// Every method taking &self is safe to call from several threads at once: the core
// decodes with per-call or per-worker scratch whenever its own is in use, the
// converters keep no state between calls (Bruker's library is called under a lock),
// and the methods that change the handle take &mut self.
unsafe impl Sync for OpenTims {}

/// Scratch for decoding frames on the calling thread: a decompression buffer and a
/// zstd context, reused by every call it is passed to. Give each thread its own.
pub struct Workspace {
    raw: NonNull<ffi::OtWorkspace>,
}

// Nothing ties a workspace to a thread; using one from two threads at once needs
// &mut from both, which the borrow checker refuses.
unsafe impl Send for Workspace {}

impl Workspace {
    pub fn new() -> Result<Workspace> {
        let mut err = ErrSlot::new();
        let raw = unsafe { ffi::ot_workspace_new(err.ptr()) };
        NonNull::new(raw)
            .map(|raw| Workspace { raw })
            .ok_or_else(|| err.take())
    }

    fn w(&mut self) -> *mut ffi::OtWorkspace {
        self.raw.as_ptr()
    }
}

impl Drop for Workspace {
    fn drop(&mut self) {
        unsafe { ffi::ot_workspace_free(self.raw.as_ptr()) };
    }
}

impl fmt::Debug for Workspace {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Workspace").finish_non_exhaustive()
    }
}

impl Drop for OpenTims {
    fn drop(&mut self) {
        unsafe { ffi::ot_close(self.raw.as_ptr()) };
    }
}

impl fmt::Debug for OpenTims {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("OpenTims")
            .field("path", &self.path)
            .field("frames", &self.num_frames())
            .finish()
    }
}

fn opt_ptr<T>(buf: &mut Option<&mut [T]>) -> *mut T {
    buf.as_deref_mut()
        .map_or(ptr::null_mut(), <[T]>::as_mut_ptr)
}

impl OpenTims {
    /// Opens a dataset (a `.d` folder) with the default [`OpenOptions`].
    pub fn open(path: impl AsRef<Path>) -> Result<OpenTims> {
        OpenOptions::new().open(path)
    }

    fn h(&self) -> *mut ffi::OtHandle {
        self.raw.as_ptr()
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    /// The lowest frame id (0 if the dataset has no frames).
    pub fn min_frame_id(&self) -> u32 {
        unsafe { ffi::ot_min_frame_id(self.h()) }
    }

    /// The highest frame id (0 if the dataset has no frames).
    pub fn max_frame_id(&self) -> u32 {
        unsafe { ffi::ot_max_frame_id(self.h()) }
    }

    pub fn num_frames(&self) -> usize {
        unsafe { ffi::ot_no_frames(self.h()) }
    }

    pub fn has_frame(&self, id: u32) -> bool {
        unsafe { ffi::ot_has_frame(self.h(), id) != 0 }
    }

    pub fn num_peaks_total(&self) -> usize {
        unsafe { ffi::ot_no_peaks_total(self.h()) }
    }

    /// The number of peaks in the largest frame.
    pub fn max_peaks_in_frame(&self) -> usize {
        unsafe { ffi::ot_max_peaks_in_frame(self.h()) }
    }

    /// All frames, sorted by id.
    pub fn frames(&self) -> Vec<FrameInfo> {
        let n = self.num_frames();
        let mut out = vec![ffi::OtFrameInfo::default(); n];
        unsafe { ffi::ot_frame_infos(self.h(), out.as_mut_ptr()) };
        out.into_iter().map(FrameInfo::from).collect()
    }

    /// The frame with the given id, if present.
    pub fn frame(&self, id: u32) -> Option<FrameInfo> {
        let mut out = ffi::OtFrameInfo::default();
        (unsafe { ffi::ot_frame_info(self.h(), id, &mut out) } != 0).then(|| out.into())
    }

    /// The total number of peaks in the given frames; frame ids may repeat.
    pub fn num_peaks_in_frames(&self, frame_ids: &[u32]) -> Result<usize> {
        let mut err = ErrSlot::new();
        let n = unsafe {
            ffi::ot_no_peaks_in_frames(self.h(), frame_ids.as_ptr(), frame_ids.len(), err.ptr())
        };
        if n == usize::MAX {
            Err(err.take())
        } else {
            Ok(n)
        }
    }

    /// Extracts the requested columns of every peak of the given frames, in the order
    /// of `frame_ids` (which may repeat), and within a frame by scan.
    pub fn query(&self, frame_ids: &[u32], columns: Columns) -> Result<Peaks> {
        let n = self.num_peaks_in_frames(frame_ids)?;
        let col = |c: Columns| if columns.contains(c) { n } else { 0 };
        let mut peaks = Peaks {
            frame: vec![0; col(Columns::FRAME)],
            scan: vec![0; col(Columns::SCAN)],
            tof: vec![0; col(Columns::TOF)],
            intensity: vec![0; col(Columns::INTENSITY)],
            mz: vec![0.0; col(Columns::MZ)],
            inv_ion_mobility: vec![0.0; col(Columns::INV_ION_MOBILITY)],
            retention_time: vec![0.0; col(Columns::RETENTION_TIME)],
            raw_intensity: vec![0; col(Columns::RAW_INTENSITY)],
            len: n,
        };
        if n == 0 || columns.is_empty() {
            return Ok(peaks);
        }
        fn p<T>(v: &mut Vec<T>) -> *mut T {
            if v.is_empty() {
                ptr::null_mut()
            } else {
                v.as_mut_ptr()
            }
        }
        check(|err| unsafe {
            ffi::ot_extract_frames(
                self.h(),
                frame_ids.as_ptr(),
                frame_ids.len(),
                p(&mut peaks.frame),
                p(&mut peaks.scan),
                p(&mut peaks.tof),
                p(&mut peaks.intensity),
                p(&mut peaks.mz),
                p(&mut peaks.inv_ion_mobility),
                p(&mut peaks.retention_time),
                p(&mut peaks.raw_intensity),
                err,
            )
        })?;
        Ok(peaks)
    }

    /// As [`query`](Self::query), for the frames `start, start + step, ...` below `end`.
    pub fn query_slice(&self, start: u32, end: u32, step: u32, columns: Columns) -> Result<Peaks> {
        if step == 0 {
            return Err(Error::InvalidArgument("step must be positive".into()));
        }
        let ids: Vec<u32> = (start..end).step_by(step as usize).collect();
        self.query(&ids, columns)
    }

    /// As [`query`](Self::query), for every frame of the dataset.
    pub fn query_all(&self, columns: Columns) -> Result<Peaks> {
        let ids: Vec<u32> = self.frames().iter().map(|f| f.id).collect();
        self.query(&ids, columns)
    }

    /// As [`query`](Self::query), into caller-provided buffers. Returns the number of
    /// peaks written to each column given.
    pub fn extract_into(&self, frame_ids: &[u32], out: PeakBuffers<'_>) -> Result<usize> {
        self.extract(None, frame_ids, out)
    }

    /// As [`extract_into`](Self::extract_into), decoding the frames one after another
    /// on the calling thread with the scratch in `ws`, instead of on the core's worker
    /// threads. For callers that run threads of their own: each with its own
    /// [`Workspace`], all on one shared handle.
    pub fn extract_into_with(
        &self,
        ws: &mut Workspace,
        frame_ids: &[u32],
        out: PeakBuffers<'_>,
    ) -> Result<usize> {
        self.extract(Some(ws), frame_ids, out)
    }

    fn extract(
        &self,
        ws: Option<&mut Workspace>,
        frame_ids: &[u32],
        mut out: PeakBuffers<'_>,
    ) -> Result<usize> {
        let n = self.num_peaks_in_frames(frame_ids)?;
        let lens = [
            ("frame", out.frame.as_ref().map(|b| b.len())),
            ("scan", out.scan.as_ref().map(|b| b.len())),
            ("tof", out.tof.as_ref().map(|b| b.len())),
            ("intensity", out.intensity.as_ref().map(|b| b.len())),
            ("mz", out.mz.as_ref().map(|b| b.len())),
            (
                "inv_ion_mobility",
                out.inv_ion_mobility.as_ref().map(|b| b.len()),
            ),
            (
                "retention_time",
                out.retention_time.as_ref().map(|b| b.len()),
            ),
            ("raw_intensity", out.raw_intensity.as_ref().map(|b| b.len())),
        ];
        for (name, len) in lens {
            if let Some(len) = len {
                if len < n {
                    return Err(Error::InvalidArgument(format!(
                        "buffer '{name}' is too small: holds {len} values, needs {n}"
                    )));
                }
            }
        }
        if n == 0 {
            return Ok(0);
        }
        let cols = (
            opt_ptr(&mut out.frame),
            opt_ptr(&mut out.scan),
            opt_ptr(&mut out.tof),
            opt_ptr(&mut out.intensity),
            opt_ptr(&mut out.mz),
            opt_ptr(&mut out.inv_ion_mobility),
            opt_ptr(&mut out.retention_time),
            opt_ptr(&mut out.raw_intensity),
        );
        check(|err| unsafe {
            match ws {
                None => ffi::ot_extract_frames(
                    self.h(),
                    frame_ids.as_ptr(),
                    frame_ids.len(),
                    cols.0,
                    cols.1,
                    cols.2,
                    cols.3,
                    cols.4,
                    cols.5,
                    cols.6,
                    cols.7,
                    err,
                ),
                Some(ws) => ffi::ot_extract_frames_ws(
                    self.h(),
                    ws.w(),
                    frame_ids.as_ptr(),
                    frame_ids.len(),
                    cols.0,
                    cols.1,
                    cols.2,
                    cols.3,
                    cols.4,
                    cols.5,
                    cols.6,
                    cols.7,
                    err,
                ),
            }
        })?;
        Ok(n)
    }

    /// The total ion current of each frame: element `i` belongs to frame
    /// `min_frame_id() + i`, and is 0 for ids absent from the dataset.
    pub fn frames_tic(&self) -> Result<Vec<u32>> {
        if self.num_frames() == 0 {
            return Ok(Vec::new());
        }
        let n = (self.max_frame_id() - self.min_frame_id()) as usize + 1;
        let mut out = vec![0u32; n];
        check(|err| unsafe { ffi::ot_per_frame_tic(self.h(), out.as_mut_ptr(), err) })?;
        Ok(out)
    }

    /// Sums peak intensities within per-scan TOF ranges, frame by frame, in parallel.
    ///
    /// `tof_start` and `tof_stop` hold `n_regions * n_scans` values, region by region:
    /// region `r` covers, in scan `s`, the TOFs in
    /// `[tof_start[r * n_scans + s], tof_stop[r * n_scans + s])`. `n_scans` must be at
    /// least the number of scans of every requested frame.
    ///
    /// Returns `frame_ids.len() * n_regions` pairs, frame by frame: for frame `k` and
    /// region `r`, element `k * n_regions + r` holds `[sum over peaks with intensity >=
    /// min_intensity, sum over all peaks]`.
    pub fn sum_intensity_in_tof_ranges(
        &self,
        frame_ids: &[u32],
        tof_start: &[i64],
        tof_stop: &[i64],
        n_scans: usize,
        min_intensity: u64,
    ) -> Result<Vec<[u64; 2]>> {
        if tof_start.len() != tof_stop.len() {
            return Err(Error::InvalidArgument(
                "tof_start and tof_stop differ in length".into(),
            ));
        }
        let n_regions = if n_scans == 0 {
            if !tof_start.is_empty() {
                return Err(Error::InvalidArgument(
                    "n_scans is 0, but ranges were given".into(),
                ));
            }
            0
        } else {
            if tof_start.len() % n_scans != 0 {
                return Err(Error::InvalidArgument(format!(
                    "the range arrays hold {} values, not a multiple of n_scans = {n_scans}",
                    tof_start.len()
                )));
            }
            tof_start.len() / n_scans
        };
        let total = frame_ids
            .len()
            .checked_mul(n_regions)
            .ok_or_else(|| Error::InvalidArgument("result too large".into()))?;
        let mut out = vec![[0u64; 2]; total];
        check(|err| unsafe {
            ffi::ot_sum_intensity_in_tof_ranges(
                self.h(),
                frame_ids.as_ptr(),
                frame_ids.len(),
                tof_start.as_ptr(),
                tof_stop.as_ptr(),
                n_regions,
                n_scans,
                min_intensity,
                out.as_mut_ptr().cast::<u64>(),
                err,
            )
        })?;
        Ok(out)
    }

    fn require_frame(&self, frame_id: u32) -> Result<()> {
        if self.has_frame(frame_id) {
            Ok(())
        } else {
            Err(Error::InvalidArgument(format!(
                "no frame with id {frame_id}"
            )))
        }
    }

    /// Converts TOF indices to m/z with the conversion of frame `frame_id`.
    pub fn tof_to_mz(&self, frame_id: u32, tofs: &[u32]) -> Result<Vec<f64>> {
        self.require_frame(frame_id)?;
        let mut out = vec![0.0; tofs.len()];
        check(|err| unsafe {
            ffi::ot_tof_to_mz(
                self.h(),
                frame_id,
                tofs.as_ptr(),
                out.as_mut_ptr(),
                tofs.len(),
                err,
            )
        })?;
        Ok(out)
    }

    /// Converts m/z values to TOF indices with the conversion of frame `frame_id`.
    pub fn mz_to_tof(&self, frame_id: u32, mzs: &[f64]) -> Result<Vec<u32>> {
        self.require_frame(frame_id)?;
        let mut out = vec![0; mzs.len()];
        check(|err| unsafe {
            ffi::ot_mz_to_tof(
                self.h(),
                frame_id,
                mzs.as_ptr(),
                out.as_mut_ptr(),
                mzs.len(),
                err,
            )
        })?;
        Ok(out)
    }

    /// Converts scan indices to inverse ion mobility (1/K0) with the conversion of frame `frame_id`.
    pub fn scan_to_inv_mobility(&self, frame_id: u32, scans: &[u32]) -> Result<Vec<f64>> {
        self.require_frame(frame_id)?;
        let mut out = vec![0.0; scans.len()];
        check(|err| unsafe {
            ffi::ot_scan_to_inv_mobility(
                self.h(),
                frame_id,
                scans.as_ptr(),
                out.as_mut_ptr(),
                scans.len(),
                err,
            )
        })?;
        Ok(out)
    }

    /// Converts inverse ion mobilities (1/K0) to scan indices with the conversion of frame `frame_id`.
    pub fn inv_mobility_to_scan(&self, frame_id: u32, inv_mobilities: &[f64]) -> Result<Vec<u32>> {
        self.require_frame(frame_id)?;
        let mut out = vec![0; inv_mobilities.len()];
        check(|err| unsafe {
            ffi::ot_inv_mobility_to_scan(
                self.h(),
                frame_id,
                inv_mobilities.as_ptr(),
                out.as_mut_ptr(),
                inv_mobilities.len(),
                err,
            )
        })?;
        Ok(out)
    }

    /// Converts TOF to m/z with a lookup table filled by Bruker's library for `frame`:
    /// faster, exact for that frame and approximate for others. `None` returns to exact
    /// conversion. Only available with Bruker's conversion.
    pub fn set_mz_lookup_frame(&mut self, frame: Option<u32>) -> Result<()> {
        check(|err| unsafe {
            ffi::ot_set_mz_lookup_frame(self.h(), frame.is_some() as c_int, frame.unwrap_or(0), err)
        })
    }

    /// As [`set_mz_lookup_frame`](Self::set_mz_lookup_frame), for inverse ion mobility;
    /// exact for all frames unless per-frame pressure compensation is used.
    pub fn set_inv_ion_mobility_lookup_frame(&mut self, frame: Option<u32>) -> Result<()> {
        check(|err| unsafe {
            ffi::ot_set_inv_ion_mobility_lookup_frame(
                self.h(),
                frame.is_some() as c_int,
                frame.unwrap_or(0),
                err,
            )
        })
    }

    /// Calls `visit(scan, tof, intensity)` for every peak of one frame, by increasing
    /// scan, without storing the peaks anywhere. Intensities are those
    /// [`query`](Self::query) returns.
    pub fn for_each_peak<F>(&self, frame_id: u32, mut visit: F) -> Result<()>
    where
        F: FnMut(u32, u32, u32),
    {
        self.try_for_each_peak(frame_id, |scan, tof, intensity| {
            visit(scan, tof, intensity);
            ControlFlow::<()>::Continue(())
        })
        .map(|_| ())
    }

    /// As [`for_each_peak`](Self::for_each_peak), stopping as soon as `visit` returns
    /// [`ControlFlow::Break`]: returns `Some` of the break value then, `None` if every
    /// peak was visited.
    pub fn try_for_each_peak<B, F>(&self, frame_id: u32, visit: F) -> Result<Option<B>>
    where
        F: FnMut(u32, u32, u32) -> ControlFlow<B>,
    {
        self.walk_peaks(None, frame_id, visit)
    }

    /// As [`for_each_peak`](Self::for_each_peak), with the scratch in `ws` instead of a
    /// decompression buffer and zstd context allocated for the call: for walking many
    /// frames, on threads of the caller's own.
    pub fn for_each_peak_with<F>(
        &self,
        ws: &mut Workspace,
        frame_id: u32,
        mut visit: F,
    ) -> Result<()>
    where
        F: FnMut(u32, u32, u32),
    {
        self.try_for_each_peak_with(ws, frame_id, |scan, tof, intensity| {
            visit(scan, tof, intensity);
            ControlFlow::<()>::Continue(())
        })
        .map(|_| ())
    }

    /// As [`try_for_each_peak`](Self::try_for_each_peak), with the scratch in `ws`.
    pub fn try_for_each_peak_with<B, F>(
        &self,
        ws: &mut Workspace,
        frame_id: u32,
        visit: F,
    ) -> Result<Option<B>>
    where
        F: FnMut(u32, u32, u32) -> ControlFlow<B>,
    {
        self.walk_peaks(Some(ws), frame_id, visit)
    }

    fn walk_peaks<B, F>(
        &self,
        ws: Option<&mut Workspace>,
        frame_id: u32,
        visit: F,
    ) -> Result<Option<B>>
    where
        F: FnMut(u32, u32, u32) -> ControlFlow<B>,
    {
        struct Ctx<B, F> {
            visit: F,
            brk: Option<B>,
            panic: Option<Box<dyn std::any::Any + Send>>,
        }

        // A panic must not unwind through C++: it is caught here, stops the walk, and
        // is resumed once the C++ side has returned.
        unsafe extern "C" fn trampoline<B, F>(
            ctx: *mut c_void,
            scan: u32,
            tof: u32,
            intensity: u32,
        ) -> c_int
        where
            F: FnMut(u32, u32, u32) -> ControlFlow<B>,
        {
            let ctx = &mut *(ctx as *mut Ctx<B, F>);
            match catch_unwind(AssertUnwindSafe(|| (ctx.visit)(scan, tof, intensity))) {
                Ok(ControlFlow::Continue(())) => 0,
                Ok(ControlFlow::Break(b)) => {
                    ctx.brk = Some(b);
                    1
                }
                Err(payload) => {
                    ctx.panic = Some(payload);
                    1
                }
            }
        }

        let mut ctx = Ctx {
            visit,
            brk: None,
            panic: None,
        };
        let mut err = ErrSlot::new();
        let ctx_ptr = &mut ctx as *mut Ctx<B, F> as *mut c_void;
        let rc = unsafe {
            match ws {
                None => ffi::ot_for_each_peak(
                    self.h(),
                    frame_id,
                    trampoline::<B, F>,
                    ctx_ptr,
                    err.ptr(),
                ),
                Some(ws) => ffi::ot_for_each_peak_ws(
                    self.h(),
                    ws.w(),
                    frame_id,
                    trampoline::<B, F>,
                    ctx_ptr,
                    err.ptr(),
                ),
            }
        };
        if let Some(payload) = ctx.panic.take() {
            resume_unwind(payload);
        }
        match rc {
            0 => Err(err.take()),
            _ => Ok(ctx.brk),
        }
    }
}
