#    OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
#    Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
#
#    Licensed under the MIT License. See LICENCE file in the project root for details.
from __future__ import annotations

import contextlib
import hashlib
import pathlib
import sqlite3
import typing
from functools import cached_property

import numpy as np
import numpy.typing as npt
import opentimspy
from opentimspy.opentimspy_cpp import pressure_compensation_strategy, conversion_method

from .dimension_translations import (
    cast_to_numpy_arrays,
    translate_values_frame_sorted,
    translate_values_frames_not_guaranteed_sorted,
)
from .sql import table2dict, table2keyed_dict, tables_names

all_columns = (
    "frame",
    "scan",
    "tof",
    "intensity",
    "mz",
    "inv_ion_mobility",
    "retention_time",
)
# Columns given on request only, outside the default selection (all_columns):
# raw_intensity is the detector count as stored, without the correction to a
# 100 ms accumulation time that "intensity" has.
extra_columns = ("raw_intensity",)
extra_columns_dtype = (np.uint32,)
available_columns = (
    list(all_columns) if opentimspy.bruker_bridge_present else list(all_columns[:4])
) + list(extra_columns)
all_columns_dtype = (np.uint32,) * 4 + (np.double,) * 3
column_to_dtype = dict(
    zip(all_columns + extra_columns, all_columns_dtype + extra_columns_dtype)
)


def _empty_arrays(specs):
    """Uninitialised arrays, like np.empty, for the large outputs of extraction.

    specs: (shape, dtype, order) per array. The memory does not come from
    numpy's allocator: on Linux numpy marks large arrays for transparent huge
    pages, and with the kernel's default settings writing to them then stalls
    on defragmenting RAM whenever it is fragmented (2-6x slower extraction on
    such a machine). Instead what happens follows opentimspy.set_huge_pages()
    (by default: arrays marked only as far as free huge pages reach, and only
    for extraction on up to 4 threads); the memory of dead arrays is kept for
    reuse, up to a limit (see huge_page_plan in huge_pages.h and MappingCache
    in opentims_pybind11.cpp). One pair of budgets for all of them.
    """
    mark, fill = opentimspy.opentimspy_cpp.huge_page_budgets()
    arrays = []
    for shape, dtype, order in specs:
        shape = (shape,) if np.ndim(shape) == 0 else tuple(shape)
        flat, hinted, filled = opentimspy.opentimspy_cpp.empty_array(
            int(np.prod(shape, dtype=np.int64)), np.dtype(dtype), mark, fill
        )
        mark -= hinted
        fill -= filled
        arrays.append(flat.reshape(shape, order=order))
    return arrays


def _empty(shape, dtype, order="C"):
    """One array from _empty_arrays."""
    return _empty_arrays([(shape, dtype, order)])[0]


def setup_opensource():
    """Set up open-source converters for m/z and ion mobility.

    Call this if the Bruker bridge is not available and you want
    to use the built-in open-source conversion routines instead
    of getting an error on data access.
    """
    opentimspy.opentimspy_cpp.setup_opensource()
    available_columns[:] = list(all_columns) + list(extra_columns)


SCANS_TYPE = npt.NDArray[np.uint32]
TOFS_TYPE = npt.NDArray[np.uint32]
INTENSITIES_TYPE = npt.NDArray[np.uint32]

RETENTION_TIMES_TYPE = npt.NDArray[np.float64]
INV_ION_MOBILITIES_TYPE = npt.NDArray[np.float64]
MZS_TYPE = npt.NDArray[np.float64]


def hash_frame(X, columns=("frame", "scan", "tof", "intensity"), algo=hashlib.blake2b):
    hashes = []
    for c in columns:
        h = algo()
        h.update(X[c])
        hashes.append(h.digest())
    return hashes


FRAMES_TYPE = typing.Union[int, typing.Iterable[int]]
COLUMNS_TYPE = typing.Union[str, typing.Tuple[str, ...]]


# TODO: make lazy evaluation for loading sqlite data frames
class OpenTIMS:
    def __init__(
        self,
        analysis_directory: str | pathlib.Path,
        pcs: pressure_compensation_strategy = pressure_compensation_strategy.NoPressureCompensation,
        cm: conversion_method | None = None,
    ):
        """Initialize OpenTIMS.

        Args:
            analysis_directory (str, unicode string): path to the folder containing 'analysis.tdf' and 'analysis.tdf_bin'.
            pcs: pressure compensation strategy (default: NoPressureCompensation).
            cm: conversion method for tof->m/z and scan->inv_ion_mobility.
                None (default): same as conversion_method.Default.
                conversion_method.Default: use the global default set by setup_bruker_so/setup_opensource.
                conversion_method.Bruker: force Bruker conversion (errors if bridge not initialized).
                conversion_method.OpenSource: force the built-in open-source converter (less precise).
                conversion_method.NoConversion: skip conversion entirely.
        """
        self.handle = None
        self._framesTIC = None
        self.analysis_directory = pathlib.Path(analysis_directory)
        if not self.analysis_directory.exists():
            raise RuntimeError(f"No such directory: {str(self.analysis_directory)}")
        if not self.analysis_directory.is_dir():
            raise RuntimeError(f"Is not a directory: {str(self.analysis_directory)}")
        if not (self.analysis_directory / "analysis.tdf").exists():
            raise RuntimeError(
                f"Missing: {str(self.analysis_directory / 'analysis.tdf')}"
            )
        if not (self.analysis_directory / "analysis.tdf_bin").exists():
            raise RuntimeError(
                f"Missing: {str(self.analysis_directory / 'analysis.tdf_bin')}"
            )
        cpp_cm = conversion_method.Default if cm is None else cm
        self.handle = opentimspy.opentimspy_cpp.TimsDataHandle(
            str(analysis_directory), pcs, cpp_cm
        )
        self.GlobalMetadata = self.table2dict("GlobalMetadata")
        self.GlobalMetadata = dict(
            zip(self.GlobalMetadata["Key"], self.GlobalMetadata["Value"])
        )
        if int(self.GlobalMetadata["TimsCompressionType"]) != 2:
            raise RuntimeError(
                f"Unsupported TimsCompressionType: {self.GlobalMetadata['TimsCompressionType']}. Updating your acquisition software *might* solve the problem."
            )
        self.peaks_cnt = self.handle.no_peaks_total()
        self.all_columns = all_columns
        self.all_columns_dtypes = all_columns_dtype
        # What query() accepts: the default columns and the extra ones.
        self.accepted_columns = all_columns + extra_columns
        self.accepted_columns_dtypes = all_columns_dtype + extra_columns_dtype

    @property
    def min_inv_ion_mobility(self) -> float:
        return float(self.GlobalMetadata["OneOverK0AcqRangeLower"])

    @property
    def max_inv_ion_mobility(self) -> float:
        return float(self.GlobalMetadata["OneOverK0AcqRangeUpper"])

    @property
    def min_mz(self) -> float:
        return float(self.GlobalMetadata["MzAcqRangeLower"])

    @property
    def max_mz(self) -> float:
        return float(self.GlobalMetadata["MzAcqRangeUpper"])

    @cached_property
    def frames(self) -> dict[str, npt.NDArray]:
        frames = self.table2dict("Frames")
        # make sure it is all sorted by retention time / frame number
        sort_order = np.argsort(frames["Id"])
        for column in frames:
            frames[column] = frames[column][sort_order]
        return frames

    @property
    def retention_times(self) -> RETENTION_TIMES_TYPE:
        """Unit: seconds."""
        return self.frames["Time"]

    @property
    def min_retention_time(self) -> float:
        return self.retention_times[0]

    @property
    def max_retention_time(self) -> float:
        return self.retention_times[-1]

    @property
    def min_frame(self) -> int:
        return self.frames["Id"][0]

    @property
    def max_frame(self) -> int:
        return self.frames["Id"][-1]

    @property
    def frames_no(self) -> int:
        return self.max_frame - self.min_frame + 1

    @property
    def min_scan(self) -> int:
        return 0

    @cached_property
    def max_scan(self) -> int:
        return self.frames["NumScans"].max() - 1

    @property
    def min_intensity(self) -> int:
        return 0

    @cached_property
    def max_intensity(self) -> int:
        return self.frames["MaxIntensity"].max()

    @property
    def ms_types(self) -> npt.NDArray[np.uint32]:
        return self.frames["MsMsType"]

    @cached_property
    def ms1_frames(self) -> FRAMES_TYPE:
        return self.frames["Id"][self.ms_types == 0]

    @cached_property
    def _ms1_mask(self) -> npt.NDArray[np.bool_]:
        _ms1_mask = np.zeros(self.frames_no, dtype=bool)
        _ms1_mask[self.ms1_frames - self.min_frame] = True
        return _ms1_mask

    @cached_property
    def ms2_frames(self) -> FRAMES_TYPE:
        return self.frames["Id"][self.ms_types != 0]

    @cached_property
    def frame_properties(self) -> dict[str, npt.NDArray]:
        return self.table2keyed_dict("Frames")

    def __len__(self):
        return self.peaks_cnt

    def __repr__(self):
        return f"OpenTIMS({self.peaks_cnt:_} peaks)"

    def __del__(self):
        self.close()

    def close(self):
        if not self.handle is None:
            del self.handle
            self.handle = None

    def __enter__(self):
        return self

    def __exit__(self, type, value, traceback):
        self.close()

    def get_sql_connection(self):
        return sqlite3.connect(self.analysis_directory / "analysis.tdf")

    def tables_names(self):
        return tables_names(self.analysis_directory / "analysis.tdf")

    def table2dict(self, name: str):
        return table2dict(self.analysis_directory / "analysis.tdf", name)

    def table2keyed_dict(self, name: str):
        with contextlib.closing(self.get_sql_connection()) as sqlcon:
            return table2keyed_dict(sqlcon, name)

    def frame2retention_time(self, frames: FRAMES_TYPE):
        frames = np.r_[frames]
        if frames.min() < self.min_frame:
            raise IndexError(
                f"Frame {frames.min()} is below the minimal one, {self.min_frame}."
            )
        if frames.max() > self.max_frame:
            raise IndexError(
                f"Frame {frames.max()} is above the maximal one, {self.max_frame}."
            )
        return np.array([self.handle.get_frame(i).time for i in frames])

    def peaks_per_frame_cnts(self, frames: FRAMES_TYPE, convert=True):
        """Return the numbers of peaks in chosen frames.

        Args:
            frames (list): frames to extract the number of peaks from.

        Returns;
            np.array: Number of peaks in each frame.
        """
        if convert:
            frames = np.array(frames, dtype=np.uint32)
        return self.handle.no_peaks_in_frames(frames)

    def _frame_ids(self, frames: FRAMES_TYPE) -> npt.NDArray[np.uint32]:
        """Validate frame ids and return them as uint32.

        Casting straight to uint32 would truncate 1.5 to 1 and wrap -1 around to
        4294967295; reject such input instead, and name the frames that are absent.
        Whole-valued floats (e.g. from a pandas column holding NaNs elsewhere) are accepted.
        """
        frames = np.r_[frames]
        if frames.size == 0:
            return np.empty(0, dtype=np.uint32)
        if np.issubdtype(frames.dtype, np.floating):
            if not np.all(np.isfinite(frames) & (frames == np.trunc(frames))):
                raise ValueError("Frame ids must be whole numbers.")
        elif not np.issubdtype(frames.dtype, np.integer):
            raise TypeError(f"Frame ids must be integers, not {frames.dtype}.")
        ids = self.frames["Id"]
        if len(ids) == 0:
            absent = np.ones(frames.shape, dtype=bool)
        else:
            idx = np.minimum(np.searchsorted(ids, frames), len(ids) - 1)
            absent = ids[idx] != frames
        if np.any(absent):
            raise IndexError(
                f"No such frame(s): {np.unique(frames[absent])[:5].tolist()}. "
                f"The dataset has frames {self.min_frame} to {self.max_frame}."
            )
        return frames.astype(np.uint32)

    def _check_columns(self, columns) -> None:
        unknown = [c for c in columns if c not in self.accepted_columns]
        if unknown:
            raise ValueError(
                f"Unknown column(s) {unknown}. Accepted column names: {self.accepted_columns}"
            )

    def _get_empty_arrays(
        self,
        size,
        selected_columns=all_columns,
    ):
        """Return a dictionary of empty numpy arrays to be filled with raw data. Some are left empty and thus not filled."""
        self._check_columns(selected_columns)

        selected = [
            (col, dtype)
            for col, dtype in zip(self.accepted_columns, self.accepted_columns_dtypes)
            if col in selected_columns
        ]
        filled = dict(
            zip(
                (col for col, _ in selected),
                _empty_arrays([(size, dtype, "C") for _, dtype in selected]),
            )
        )
        return {
            col: filled[col] if col in filled else np.empty(0, dtype=dtype)
            for col, dtype in zip(self.accepted_columns, self.accepted_columns_dtypes)
        }

    def _sanitize_user_provided_arrays(
        self,
        size: int,
        arrays: dict[str, npt.NDArray],
        check: bool = True,
    ) -> dict[str, npt.NDArray]:
        final_arrays = {}
        for col, col_dtype in zip(self.accepted_columns, self.accepted_columns_dtypes):
            if col in arrays:
                arr = arrays[col]
                if check:
                    if arr.dtype != col_dtype:
                        raise TypeError(
                            f"Array for column '{col}' must have dtype {np.dtype(col_dtype)}, not {arr.dtype}."
                        )
                    if len(arr) != size:
                        raise ValueError(
                            f"Array for column '{col}' must have length {size}, not {len(arr)}."
                        )
            else:
                arr = np.empty(shape=0, dtype=col_dtype)
            final_arrays[col] = arr
        return final_arrays

    def query(
        self,
        frames: FRAMES_TYPE = None,
        columns: COLUMNS_TYPE | dict[str, npt.NDArray] = all_columns,
        _sanitize: bool = True,
    ):
        """Get data from a selection of frames.

        Args:
            frames (int, iterable, None): Frames to choose. Passing an integer results in extracting that one frame. Default: all of them.
            columns (tuple|str|dict): which columns to extract? Default: all_columns, that is every column but the extra ones ("raw_intensity": intensities as stored, without the correction to a 100 ms accumulation time that "intensity" has; ask for it by name). Be default, provide a tuple with column name strings. If you provide one string, it will be a column. If you provide a dictionary, it should map column names to arrays you provide yourself for the outputs instead of having to trouble us. The latter makes sense if you want to store data on disk in a memory mapped files. We do check if your arrays match necessry column types and size.
            _sanitize (bool): if False, skip the Python-side checks of user-provided arrays. The C++ side still rejects arrays that have the wrong dtype, are read-only, non-contiguous or too short.
        Returns:
            dict: columns to numpy array mapping.
        """
        if isinstance(columns, str):
            columns = (columns,)

        self._check_columns(columns)

        if frames is None:
            frames = self.frames["Id"]

        frames = self._frame_ids(frames)
        try:
            size = self.peaks_per_frame_cnts(frames, convert=False)
            own_arrays = not isinstance(columns, dict)
            arrays = (
                self._get_empty_arrays(size, columns)
                if own_arrays
                else self._sanitize_user_provided_arrays(size, columns, check=_sanitize)
            )

            # Our own arrays got their huge pages in _empty_arrays already;
            # the caller's get them from the C++ core (see opentimspy.set_huge_pages).
            self.handle.extract_frames(
                frames, **arrays, huge_pages=not own_arrays
            )  # packs arrays with data
        except RuntimeError as e:
            # C++ throws std::logic_error (mapped to RuntimeError by pybind11) when
            # no conversion method was set up before opening the handle.
            if "Default conversion method" in str(e):
                raise RuntimeError(
                    "Please install 'opentims_bruker_bridge' if you want to use Bruker's conversion methods."
                ) from e
            raise
        return {c: arrays[c] for c in columns}

    def query_iter(
        self, frames: FRAMES_TYPE = None, columns: COLUMNS_TYPE = all_columns
    ):
        """Iterate data from a selection of frames.

        Args:
            frames (int, iterable, slice, None): Frames to choose. Passing an integer results in extracting that one frame. Default: all of them.
            columns (tuple): which columns to extract? Defaults to all possible columns.
        Yields:
            dict: columnt to numpy array mapping.
        """
        if frames is None:
            for frame_id in self.frames["Id"]:
                yield self.query(frame_id, columns)
        else:
            for fr in np.r_[frames]:
                yield self.query(fr, columns)

    def sum_intensity_in_tof_ranges(
        self,
        frames: FRAMES_TYPE,
        tof_start: npt.ArrayLike,
        tof_stop: npt.ArrayLike,
        min_intensity: float = 0,
    ) -> npt.NDArray[np.uint64]:
        """Sum peak intensities within per-scan TOF ranges, frame by frame.

        For every frame and every region, adds up the intensities of the frame's
        peaks whose TOF lies in the region's half-open range for the peak's scan,
        ``tof_start[region, scan] <= tof < tof_stop[region, scan]``. A range with
        start >= stop is empty, so a region need not cover every scan. Regions are
        summed independently and may overlap.

        Each frame is decompressed once, for all regions, in C++ on the opentims
        worker threads (see ``opentimspy.set_num_threads``), and no peak is stored:
        much faster, and lighter on memory, than ``query`` followed by numpy. The
        GIL is released meanwhile. Intensities are the ones ``query`` returns.

        Args:
            frames: frame ids, as for ``query``; may repeat. Frames are read in
                the order given, so sorted ids read the file nearly sequentially.
            tof_start, tof_stop: integer arrays of shape (regions, scans). The scan
                axis must cover every scan of the requested frames (scans are
                numbered from 0, so ``max_scan + 1`` columns always do).
            min_intensity: peaks below this intensity are left out of the first
                of the two sums returned. Intensities are whole numbers, so a
                fractional value acts as the next whole number up.

        Returns:
            np.ndarray of uint64, shape (frames, regions, 2): ``[..., 0]`` sums the
            peaks with intensity >= min_intensity, ``[..., 1]`` every peak in range.
        """
        frames = self._frame_ids(frames)
        tof_start = np.asarray(tof_start)
        tof_stop = np.asarray(tof_stop)
        for name, bounds in (("tof_start", tof_start), ("tof_stop", tof_stop)):
            if bounds.ndim != 2:
                raise ValueError(f"{name} must be two-dimensional, (regions, scans); got shape {bounds.shape}.")
            if not (np.issubdtype(bounds.dtype, np.integer) or bounds.dtype == np.bool_):
                raise TypeError(f"{name} must hold integers (TOF indices), not {bounds.dtype}.")
        if tof_start.shape != tof_stop.shape:
            raise ValueError(f"tof_start and tof_stop must have the same shape; got {tof_start.shape} and {tof_stop.shape}.")
        # TOF indices are uint32, so clipping to int64 never changes which peaks a range holds.
        limit = np.iinfo(np.int64).max
        tof_start, tof_stop = (
            np.clip(b, 0, limit).astype(np.int64) if b.dtype == np.uint64 else b.astype(np.int64)
            for b in (tof_start, tof_stop)
        )
        if not np.isfinite(min_intensity) or min_intensity < 0:
            raise ValueError(f"min_intensity must be finite and nonnegative, not {min_intensity}.")
        threshold = int(min(np.ceil(min_intensity), np.iinfo(np.uint64).max))
        return self.handle.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop, threshold)

    def __iter__(self):
        yield from self.query_iter()

    def _frames_in_retention_time_range(
        self, min_retention_time: float, max_retention_time: float
    ) -> npt.NDArray:
        """Ids of frames with retention time in [min_retention_time, max_retention_time)."""
        first, last = np.searchsorted(
            self.retention_times, (min_retention_time, max_retention_time)
        )
        return self.frames["Id"][first:last]

    def rt_query(
        self,
        min_retention_time: float,
        max_retention_time: float,
        columns: COLUMNS_TYPE = all_columns,
    ):
        """Get data from a selection of frames based on retention times.

        Get all frames corresponding to retention times in the half-open interval
        [min_retention_time, max_retention_time). Retention time is in seconds.

        Args:
            min_retention_time (float): Minimal retention time (in seconds).
            max_retention_time (float): Maximal retention time, exclusive (in seconds).
            columns (tuple): which columns to extract? Defaults to all possible columns.

        Returns:
            dict: column to numpy array mapping.
        """
        frames = self._frames_in_retention_time_range(
            min_retention_time, max_retention_time
        )
        return self.query(frames, columns)

    def rt_query_iter(
        self, min_retention_time: float, max_retention_time: float, columns=all_columns
    ):
        """Iterate data from a selection of frames based on retention times.

        Get all frames corresponding to retention times in the half-open interval
        [min_retention_time, max_retention_time). Retention time is in seconds.

        Args:
            min_retention_time (float): Minimal retention time (in seconds).
            max_retention_time (float): Maximal retention time, exclusive (in seconds).
            columns (tuple): which columns to extract? Defaults to all possible columns.

        Yields:
            dict: column to numpy array mapping.
        """
        frames = self._frames_in_retention_time_range(
            min_retention_time, max_retention_time
        )
        yield from self.query_iter(frames, columns)

    def frame_array(self, frame: int):
        """Get a 2D array of data for a given frame.

        Args:
            frame (int, iterable, slice): Frame to output.

        Returns:
            np.array: Array with 4 columns: frame numbers, scan numbers, time of flights, and intensities in the selected frame.
        """
        try:
            fr = self.handle.get_frame(frame)
        except IndexError:
            raise IndexError(
                f"Frame {frame} is not between {self.min_frame} and {self.max_frame}."
            )
        X = np.empty(shape=(fr.num_peaks, 4), dtype=np.uint32, order="F")
        if fr.num_peaks > 0:
            fr.save_to_pybuffer(X)
        return X

    def frame_arrays(self, frames: FRAMES_TYPE):
        """Get raw data from a selection of frames.

        Contains only those types that share the underlying type (uint32), which consists of 'frame','scan','tof', and 'intensity'.

        Args:
            frames (iterable): Frames to chose.
        Returns:
            np.array: raw data from the selection of frames.
        """
        frames = self._frame_ids(frames)
        try:
            peaks_cnt = self.handle.no_peaks_in_frames(frames)
            X = _empty((peaks_cnt, 4), np.uint32, order="F")
            self.handle.extract_frames(frames, X, huge_pages=False)
            return X
        except IndexError:
            raise IndexError(
                f"Some frames are not between {self.min_frame} and {self.max_frame}."
            )

    def frame_arrays_slice(self, frames_slice):
        """Get raw data from a slice of frames.

        Contains only those types that share the underlying type (uint32), which consists of 'frame','scan','tof', and 'intensity'.

        Args:
            frames_slice (slice): A slice defining which frames to chose.
        Returns:
            np.array: raw data from the selection of frames.
        """
        start = self.min_frame if frames_slice.start is None else frames_slice.start
        stop = self.max_frame + 1 if frames_slice.stop is None else frames_slice.stop
        step = 1 if frames_slice.step is None else frames_slice.step
        if step == 0:
            raise RuntimeError("frame_arrays_slice: step must be > 0")
        peaks_cnt = self.handle.no_peaks_in_slice(start, stop, step)
        X = _empty((peaks_cnt, 4), np.uint32, order="F")
        self.handle.extract_frames_slice(start, stop, step, X, huge_pages=False)
        return X

    def get_separate_frames(self, frame_ids, columns: COLUMNS_TYPE = all_columns):
        self._check_columns(columns)
        # The result has one entry per frame, so decode each frame once.
        frame_ids = list(dict.fromkeys(frame_ids))
        names = self.accepted_columns
        col_b = [col in columns for col in names]
        A = self.handle.extract_separate_frames(frame_ids, *col_b)
        ret = {}
        for ii in range(len(frame_ids)):
            X = {}
            for jj in range(len(names)):
                if col_b[jj]:
                    X[names[jj]] = A[jj][ii]
            ret[frame_ids[ii]] = X
        return ret

    def use_mz_lookup(self, frame: int | None = 1):
        """Convert tof indices to m/z with a lookup table instead of Bruker's library.

        Bruker's library converts one frame at a time and can only be called by one
        thread at a time, which limits parallel extraction. The table holds the m/z of
        every tof index for `frame`, computed once by Bruker's library, and is then used
        for all frames by all threads.

        Values are exact for `frame` and approximate for other frames: Bruker's m/z
        calibration changes slightly from frame to frame (by at most 0.16 ppm over four
        test datasets). Can be called again with another frame, which refills the same
        table. Only available with Bruker's conversion.

        Args:
            frame (int | None): frame whose calibration to use; None returns to exact conversion.
        """
        self.handle.set_mz_lookup_frame(frame)

    def use_inv_ion_mobility_lookup(self, frame: int | None = 1):
        """Convert scans to inverse ion mobility with a lookup table instead of Bruker's library.

        Like `use_mz_lookup`, for inverse ion mobility. Exact for all frames with
        NoPressureCompensation or AnalyisGlobalPressureCompensation, since then the
        conversion is the same in every frame. With PerFramePressureCompensation the
        table applies the pressure correction of `frame` to all frames, so the per-frame
        part of the correction is lost (up to 1.2 scan steps over three test datasets).

        Args:
            frame (int | None): frame whose calibration to use; None returns to exact conversion.
        """
        self.handle.set_inv_ion_mobility_lookup_frame(frame)

    def __getitem__(self, frames: FRAMES_TYPE):
        """Get raw data array for given frames and scans.

        Contains only those types that share the underlying type (uint32), which consists of 'frame','scan','tof', and 'intensity'.
        This function is purely syntactic sugar.
        You should not believe this to be any faster than the query method.

        Args:
            frames (int, slice, iterable): Frames to be collected.

        Returns:
            np.array: Array with 4 columns: frame numbers, scan numbers, time of flights, and intensities in the selected frame.
        """
        if isinstance(frames, int):
            return self.frame_array(frames)
        if isinstance(frames, slice):
            return self.frame_arrays_slice(frames)
        return self.frame_arrays(frames)

    def get_hash(
        self,
        columns: COLUMNS_TYPE = ("frame", "scan", "tof", "intensity"),
        algo=hashlib.blake2b,
    ):
        """Calculate a data-set-wide hash.

        Defaults to raw data that are all uint32.

        Args:
            columns (list): Columns for which to calculate the hash.
            algo (object): Class with a call method for restarting hash calculations and an update method that accepts data.
        Returns:
            binary str: A hash.
        """
        h = algo()
        for X in self.query_iter(columns=columns):
            for c in columns:
                h.update(X[c])
        return h.digest()

    def get_hashes(
        self,
        columns: COLUMNS_TYPE = ("frame", "scan", "tof", "intensity"),
        algo: typing.Callable = hashlib.blake2b,
    ):
        """Calculate a hashes for each frame.

        Defaults to raw data that are all uint32.

        Args:
            columns (list): Columns for which to calculate the hash.
            algo (object): Class with a call method for restarting hash calculations and an update method that accepts data.
        Returns:
            list: Frame specifc hashes.
        """
        return [
            hash_frame(X, columns, algo)
            for X in self.query_iter(columns=columns)
        ]

    def retention_time_to_frame(
        self,
        retention_time: float | npt.NDArray[float] | list[float],
        _buffer: int = 1,
    ) -> np.array:
        """Transform retention times into their corresponding frame numbers.

        Each time maps to the first frame finishing at or after it. Times later
        than the last frame by at most _buffer seconds map to the last frame;
        later ones raise ValueError.

        Arguments:
            retention_time (np.array): Retention times [second].
            _buffer (float): Tolerance past the last frame [second].

        Returns:
            np.array: frame numbers.
        """
        retention_time = np.array(
            retention_time
        )  # if someone passes a float or a pandas.Series
        if not np.all(retention_time <= self.max_retention_time + _buffer):
            raise ValueError("Some retention times were higher than the latest one.")
        res = np.searchsorted(self.retention_times, retention_time)
        # times past the last frame, but within _buffer, belong to the last frame
        return self.frames["Id"][np.minimum(res, len(self.retention_times) - 1)]

    def MS1_retention_time_to_frame(
        self,
        retention_time: float | npt.NDArray[float] | list[float],
        _buffer: int = 1,
    ) -> np.array:
        """Transform retention times into the corresponding MS1 frame numbers.

        Like retention_time_to_frame, but only MS1 frames are considered: each
        time maps to the first MS1 frame finishing at or after it, and _buffer
        applies to the last MS1 frame.

        Arguments:
            retention_time (np.array): Retention times [second].
            _buffer (float): Tolerance past the last MS1 frame [second].

        Returns:
            np.array: MS1 frame numbers.
        """
        # TODO: this allocates extra space and sucks...
        retention_time = np.array(
            retention_time
        )  # if someone passes a float or a pandas.Series
        all_ms1_rts = self.retention_times[self.ms_types == 0]
        if not np.all(retention_time <= all_ms1_rts[-1] + _buffer):
            raise ValueError("Some retention times were higher than the last MS1 one.")
        res = np.searchsorted(all_ms1_rts, retention_time)
        # times past the last MS1 frame, but within _buffer, belong to that frame
        return self.ms1_frames[np.minimum(res, len(all_ms1_rts) - 1)]

    def frame_to_retention_time(self, frame: FRAMES_TYPE) -> np.array:
        """Transform frames into their corresponding retention times.

        Frame ids absent from the dataset raise IndexError.

        Arguments:
            frame (np.array): Frame ids.

        Returns:
            np.array: retention time when a frame finishes [second].
        """
        frame = np.asarray(frame)
        ids = self.frames["Id"]
        idx = np.minimum(np.searchsorted(ids, frame), len(ids) - 1)
        if not np.all(ids[idx] == frame):
            missing = np.setdiff1d(frame, ids)
            raise IndexError(f"No such frame(s): {missing[:5].tolist()}.")
        return self.retention_times[idx]

    def scan_to_inv_ion_mobility(
        self,
        scan: np.array,
        frame: np.array,
    ) -> np.array:
        """Transform scans into their corresponding inverse ion mobilities.

        Frames may come in any order; they are sorted internally, which costs
        O(n log n). If they are already sorted, use 'scan_to_inv_ion_mobility_frame_sorted'.

        Neither the values nor the frame ids are checked.

        Arguments:
            scan (np.array): Scan numbers.
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.

        Returns:
            np.array: inverse ion mobilities [1/K0].
        """
        scan, frame = cast_to_numpy_arrays(scan, frame)
        return translate_values_frames_not_guaranteed_sorted(
            x=scan,
            frame=frame,
            bruker_translator_foo=self.handle.scan_to_inv_mobility,
            x_dtype=np.uint32,
            result_dtype=np.double,
        )

    def scan_to_inv_ion_mobility_frame_sorted(
        self,
        scan: np.array,
        frame: np.array,
    ) -> np.array:
        """Transform scans into their corresponding inverse ion mobilities.

        Runs in O(n). Meant for input sorted by frame: values are converted one
        run of equal frames at a time, so unsorted input still gives correct
        results, just with one converter call per run.

        Neither the values nor the frame ids are checked.

        Arguments:
            scan (np.array): Scan numbers.
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.

        Returns:
            np.array: inverse ion mobilities [1/K0].
        """
        scan, frame = cast_to_numpy_arrays(scan, frame)
        return translate_values_frame_sorted(
            x_frame_sorted=scan,
            frame_sorted=frame,
            bruker_translator_foo=self.handle.scan_to_inv_mobility,
            x_dtype=np.uint32,
            result_dtype=np.double,
        )

    def inv_ion_mobility_to_scan(
        self,
        inv_ion_mobility: np.array,
        frame: np.array,
        _buffer: float = 0.0,
    ) -> np.array:
        """Transform inverse ion mobilities into their corresponding scan numbers.

        Scans correspond to individual emptyings of the second TIMS trap.

        Frames may come in any order; they are sorted internally, which costs
        O(n log n). If they are already sorted, use 'inv_ion_mobility_to_scan_frame_sorted'.

        Neither the values nor the frame ids are checked.

        Arguments:
            inv_ion_mobility (np.array): Inverse ion mobility values [1/K0].
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.
            _buffer: ignored; kept for backward compatibility.

        Returns:
            np.array: scan numbers (uint32).
        """
        inv_ion_mobility, frame = cast_to_numpy_arrays(inv_ion_mobility, frame)
        return translate_values_frames_not_guaranteed_sorted(
            x=inv_ion_mobility,
            frame=frame,
            bruker_translator_foo=self.handle.inv_mobility_to_scan,
            x_dtype=np.double,
            result_dtype=np.uint32,
        )

    def inv_ion_mobility_to_scan_frame_sorted(
        self,
        inv_ion_mobility: np.array,
        frame: np.array,
        _buffer: float = 0.0,
    ) -> np.array:
        """Transform inverse ion mobilities into their corresponding scan numbers.

        Scans correspond to individual emptyings of the second TIMS trap.

        Runs in O(n). Meant for input sorted by frame: values are converted one
        run of equal frames at a time, so unsorted input still gives correct
        results, just with one converter call per run.

        Neither the values nor the frame ids are checked.

        Arguments:
            inv_ion_mobility (np.array): Inverse ion mobility values [1/K0].
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.
            _buffer: ignored; kept for backward compatibility.

        Returns:
            np.array: scan numbers (uint32).
        """
        inv_ion_mobility, frame = cast_to_numpy_arrays(inv_ion_mobility, frame)
        return translate_values_frame_sorted(
            x_frame_sorted=inv_ion_mobility,
            frame_sorted=frame,
            bruker_translator_foo=self.handle.inv_mobility_to_scan,
            x_dtype=np.double,
            result_dtype=np.uint32,
        )

    def __tof_to_mz_assertions(
        self,
        tof: np.array,
        frame: np.array,
    ) -> None:
        if np.any(frame < self.min_frame):
            raise IndexError("Some frames were below the minimal one.")
        if np.any(frame > self.max_frame):
            raise IndexError("Some frames were above the maximal one.")

    def tof_to_mz(self, tof: np.array, frame: np.array) -> np.array:
        """Transform time of flight indices (tof) into their corresponding mass to charge ratios (m/z).

        Frames may come in any order; they are sorted internally, which costs
        O(n log n). If they are already sorted, use 'tof_to_mz_frame_sorted'.

        Frame ids outside [min_frame, max_frame] raise IndexError; the values
        themselves are not checked.

        Arguments:
            tof (np.array): Time of flight indices.
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.

        Returns:
            np.array: m/z values.
        """
        tof, frame = cast_to_numpy_arrays(tof, frame)
        self.__tof_to_mz_assertions(tof, frame)
        return translate_values_frames_not_guaranteed_sorted(
            x=tof,
            frame=frame,
            bruker_translator_foo=self.handle.tof_to_mz,
            x_dtype=np.uint32,
            result_dtype=np.double,
        )

    def tof_to_mz_frame_sorted(self, tof: np.array, frame: np.array) -> np.array:
        """Transform time of flight indices (tof) into their corresponding mass to charge ratios (m/z).

        Runs in O(n). Meant for input sorted by frame: values are converted one
        run of equal frames at a time, so unsorted input still gives correct
        results, just with one converter call per run.

        Frame ids outside [min_frame, max_frame] raise IndexError; the values
        themselves are not checked.

        Arguments:
            tof (np.array): Time of flight indices.
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.

        Returns:
            np.array: m/z values.
        """
        tof, frame = cast_to_numpy_arrays(tof, frame)
        self.__tof_to_mz_assertions(tof, frame)
        return translate_values_frame_sorted(
            x_frame_sorted=tof,
            frame_sorted=frame,
            bruker_translator_foo=self.handle.tof_to_mz,
            x_dtype=np.uint32,
            result_dtype=np.double,
        )

    def mz_to_tof(
        self,
        mz: np.array,
        frame: np.array,
        _buffer: float = 0.0,
    ) -> np.array:
        """Transform mass to charge ratios (m/z) into their corresponding time of flight indices (tof).

        Frames may come in any order; they are sorted internally, which costs
        O(n log n). If they are already sorted, use 'mz_to_tof_frame_sorted'.

        Neither the values nor the frame ids are checked.

        Arguments:
            mz (np.array): m/z values.
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.
            _buffer: ignored; kept for backward compatibility.

        Returns:
            np.array: time of flight indices (uint32).
        """
        mz, frame = cast_to_numpy_arrays(mz, frame)
        return translate_values_frames_not_guaranteed_sorted(
            x=mz,
            frame=frame,
            bruker_translator_foo=self.handle.mz_to_tof,
            x_dtype=np.double,
            result_dtype=np.uint32,
        )

    def mz_to_tof_frame_sorted(
        self,
        mz: np.array,
        frame: np.array,
        _buffer: float = 0.0,
    ) -> np.array:
        """Transform mass to charge ratios (m/z) into their corresponding time of flight indices (tof).

        Runs in O(n). Meant for input sorted by frame: values are converted one
        run of equal frames at a time, so unsorted input still gives correct
        results, just with one converter call per run.

        Neither the values nor the frame ids are checked.

        Arguments:
            mz (np.array): m/z values.
            frame (np.array): Ids of the frames the values come from; conversion
                is calibrated per frame.
            _buffer: ignored; kept for backward compatibility.

        Returns:
            np.array: time of flight indices (uint32).
        """
        mz, frame = cast_to_numpy_arrays(mz, frame)
        return translate_values_frame_sorted(
            x_frame_sorted=mz,
            frame_sorted=frame,
            bruker_translator_foo=self.handle.mz_to_tof,
            x_dtype=np.double,
            result_dtype=np.uint32,
        )

    def framesTIC(self):
        """Get the Total Ion Current for each frame.

        Returns:
            np.array: Total Ion Current values per each frame. Frame N has its TIC at index N - min_frame;
            frame ids absent from the dataset have 0.
        """
        # Cached per instance (an lru_cache on the method would keep self alive);
        # callers get a copy, so they cannot alter the cached values.
        if self._framesTIC is None:
            res = np.empty(shape=self.frames_no, dtype=np.uint32)
            self.handle.per_frame_TIC(res)
            self._framesTIC = res
        return self._framesTIC.copy()

    def count_frame_scan_occurrences(
        self,
        frames: FRAMES_TYPE | None = None,
        counts: npt.NDArray | None = None,
    ):
        """Count the number of (frame,scan) pairs among all events.

        Parameters
        ----------
        frames : FRAMES_TYPE or None, optional
            The frame index or indices for which to count scan events. Can be an int,
            array-like of ints, or None. If None, all frame IDs in `self.frames["Id"]`
            are used.
        counts : numpy.ndarray or None, optional
            A 2D NumPy array of shape (max_frame + 1, max_scan + 1) used to store the counts.
            If None, a new array of zeros with dtype `np.uint64` and appropriate shape is created.

        Returns
        -------
        numpy.ndarray
            A 2D array where entry (i, j) represents the number of times scan `j` appears
            in frame `i`.

        Raises
        ------
        TypeError
            If `counts` is provided and is not a NumPy array.
        """
        if counts is None:
            counts = np.zeros(
                dtype=np.uint64,
                shape=(self.max_frame + 1, self.max_scan + 1),
            )
        if not isinstance(counts, np.ndarray):
            raise TypeError("'counts' must be a numpy array.")

        if frames is None:
            frames = self.frames["Id"]

        if isinstance(frames, int):
            frames = np.array([frames], dtype=np.uint32)

        for frame in frames:
            scans = self.query(frame, columns="scan")["scan"]
            scans, occurrences = np.unique(scans, return_counts=True)
            counts[frame, scans] = occurrences
        return counts
