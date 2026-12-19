"""Tests for OpenTIMS Python API — properties, slicing, TIC, error paths."""
from pathlib import Path

import numpy as np
import pytest

from opentimspy import OpenTIMS, conversion_method

data_path = Path(__file__).parent / "test.d"


@pytest.fixture(scope="module")
def ot():
    with OpenTIMS(data_path, cm=conversion_method.OpenSource) as handle:
        yield handle


# --- frame metadata properties ---

def test_min_frame(ot):
    assert ot.min_frame >= 1

def test_max_frame_gte_min(ot):
    assert ot.max_frame >= ot.min_frame

def test_frames_no(ot):
    assert ot.frames_no == ot.max_frame - ot.min_frame + 1

def test_min_scan_is_zero(ot):
    assert ot.min_scan == 0

def test_max_scan_positive(ot):
    assert ot.max_scan > 0

def test_retention_times_length(ot):
    assert len(ot.retention_times) == ot.frames_no

def test_retention_times_monotone(ot):
    assert np.all(np.diff(ot.retention_times) >= 0)

def test_ms1_ms2_cover_all_frames(ot):
    all_frames = set(range(ot.min_frame, ot.max_frame + 1))
    covered = set(ot.ms1_frames) | set(ot.ms2_frames)
    assert covered == all_frames

def test_ms1_ms2_disjoint(ot):
    assert len(set(ot.ms1_frames) & set(ot.ms2_frames)) == 0


# --- framesTIC ---

def test_framesthetic_length(ot):
    tic = ot.framesTIC()
    assert len(tic) == ot.frames_no

def test_framesthetic_dtype(ot):
    assert ot.framesTIC().dtype == np.uint32

def test_framesthetic_nonnegative(ot):
    assert np.all(ot.framesTIC() >= 0)

def test_framesthetic_nonzero(ot):
    # test data has peaks, so at least one frame should have TIC > 0
    assert np.any(ot.framesTIC() > 0)


# --- frame_array ---

def test_frame_array_shape(ot):
    X = ot.frame_array(ot.min_frame)
    assert X.ndim == 2
    assert X.shape[1] == 4

def test_frame_array_dtype(ot):
    X = ot.frame_array(ot.min_frame)
    assert X.dtype == np.uint32

def test_frame_array_invalid_raises(ot):
    with pytest.raises(IndexError):
        ot.frame_array(ot.max_frame + 1)


# --- frame_arrays_slice ---

def test_frame_arrays_slice_all(ot):
    X = ot.frame_arrays_slice(slice(None, None))
    assert X.shape[1] == 4
    assert X.dtype == np.uint32

def test_frame_arrays_slice_single(ot):
    X_single = ot.frame_arrays_slice(slice(ot.min_frame, ot.min_frame + 1))
    X_array = ot.frame_array(ot.min_frame)
    assert X_single.shape == X_array.shape
    assert np.array_equal(np.sort(X_single, axis=0), np.sort(X_array, axis=0))

def test_frame_arrays_slice_step_zero_raises(ot):
    with pytest.raises(RuntimeError):
        ot.frame_arrays_slice(slice(ot.min_frame, ot.max_frame, 0))

def test_frame_arrays_slice_empty(ot):
    # end < start yields empty result, not a crash
    X = ot.frame_arrays_slice(slice(ot.max_frame, ot.min_frame))
    assert X.shape[0] == 0


# --- query ---

def test_query_all_columns_returns_dict(ot):
    result = ot.query(columns=("frame", "scan", "tof", "intensity"))
    assert isinstance(result, dict)
    assert set(result.keys()) == {"frame", "scan", "tof", "intensity"}

def test_query_lengths_consistent(ot):
    result = ot.query(columns=("frame", "scan", "tof", "intensity"))
    lengths = {len(v) for v in result.values()}
    assert len(lengths) == 1

def test_query_frame_values_in_range(ot):
    result = ot.query(columns=("frame",))
    assert np.all(result["frame"] >= ot.min_frame)
    assert np.all(result["frame"] <= ot.max_frame)

def test_query_scan_values_in_range(ot):
    result = ot.query(columns=("scan",))
    assert np.all(result["scan"] >= ot.min_scan)
    assert np.all(result["scan"] <= ot.max_scan)

def test_query_intensity_positive(ot):
    result = ot.query(columns=("intensity",))
    assert np.all(result["intensity"] > 0)

def test_query_single_frame(ot):
    result_single = ot.query(ot.min_frame, columns=("frame", "scan", "tof", "intensity"))
    assert np.all(result_single["frame"] == ot.min_frame)


# --- query_iter ---

def test_query_iter_concatenates_to_query(ot):
    cols = ("frame", "scan", "tof", "intensity")
    from_query = ot.query(columns=cols)
    chunks = list(ot.query_iter(columns=cols))
    assert len(chunks) > 0
    concatenated = {c: np.concatenate([ch[c] for ch in chunks]) for c in cols}
    for c in cols:
        assert np.array_equal(from_query[c], concatenated[c])


# --- context manager ---

def test_context_manager_closes():
    with OpenTIMS(data_path, cm=conversion_method.OpenSource) as handle:
        assert handle.handle is not None
    assert handle.handle is None


# --- user-provided output arrays ---

@pytest.mark.parametrize("sanitize", [True, False])
def test_query_fills_user_provided_arrays(ot, sanitize):
    expected = ot.query(columns=("frame", "mz"))
    arrays = {
        "frame": np.zeros(len(expected["frame"]), dtype=np.uint32),
        "mz": np.zeros(len(expected["mz"]), dtype=np.double),
    }
    result = ot.query(columns=arrays, _sanitize=sanitize)
    assert result["frame"] is arrays["frame"]
    assert result["mz"] is arrays["mz"]
    np.testing.assert_array_equal(arrays["frame"], expected["frame"])
    np.testing.assert_array_equal(arrays["mz"], expected["mz"])


def test_query_rejects_wrong_size_user_array(ot):
    with pytest.raises(ValueError, match="length"):
        ot.query(columns={"frame": np.zeros(1, dtype=np.uint32)})


# --- frame id validation in query / frame_arrays ---

@pytest.mark.parametrize("method", ["query", "frame_arrays"])
def test_fractional_frame_rejected(ot, method):
    with pytest.raises(ValueError, match="whole numbers"):
        getattr(ot, method)([ot.min_frame + 0.5])

@pytest.mark.parametrize("method", ["query", "frame_arrays"])
def test_negative_frame_rejected(ot, method):
    with pytest.raises(IndexError, match=r"No such frame\(s\): \[-1\]"):
        getattr(ot, method)([-1])

@pytest.mark.parametrize("method", ["query", "frame_arrays"])
def test_huge_frame_rejected(ot, method):
    # 2**32 + min_frame would wrap around to min_frame in uint32
    with pytest.raises(IndexError, match="No such frame"):
        getattr(ot, method)([2**32 + ot.min_frame])

def test_non_numeric_frame_rejected(ot):
    with pytest.raises(TypeError, match="integers"):
        ot.query(["1"])
    with pytest.raises(TypeError, match="integers"):
        ot.query([True])

def test_whole_float_frames_accepted(ot):
    as_float = ot.query([float(ot.min_frame)], columns="tof")
    as_int = ot.query([ot.min_frame], columns="tof")
    np.testing.assert_array_equal(as_float["tof"], as_int["tof"])

def test_empty_frame_list(ot):
    assert len(ot.query([], columns="tof")["tof"]) == 0


# --- output arrays allocated outside numpy (opentimspy.opentims._empty) ---

def test_query_outputs_are_ordinary_arrays(ot):
    D = ot.query()
    n = ot.peaks_per_frame_cnts(np.arange(ot.min_frame, ot.max_frame + 1), convert=False)
    for col, arr in D.items():
        assert arr.shape == (n,)
        assert arr.flags.c_contiguous and arr.flags.writeable and arr.flags.aligned
    D["tof"][:] = 7  # writable memory, really
    assert np.all(D["tof"] == 7)

def test_frame_arrays_match_query(ot):
    frames = np.arange(ot.min_frame, ot.max_frame + 1)
    X = ot.frame_arrays(frames)
    S = ot.frame_arrays_slice(slice(None, None))
    D = ot.query(frames, ("frame", "scan", "tof", "intensity"))
    for M in (X, S):
        assert M.flags.f_contiguous and M.flags.writeable and M.dtype == np.uint32
        for i, col in enumerate(("frame", "scan", "tof", "intensity")):
            assert np.array_equal(M[:, i], D[col])

@pytest.mark.parametrize("shape, order", [(0, "C"), (5, "C"), ((0, 4), "F"), ((3, 4), "F")])
def test_empty_helper_shapes(shape, order):
    from opentimspy.opentims import _empty
    for dtype in (np.uint32, np.double):
        A = _empty(shape, dtype, order=order)
        assert A.shape == ((shape,) if np.ndim(shape) == 0 else shape)
        assert A.dtype == dtype and A.flags.writeable
        assert A.flags.f_contiguous if order == "F" else A.flags.c_contiguous
        assert A.base is not None  # a view of the malloc'd buffer, not a numpy-allocated copy

def test_empty_helper_frees_memory():
    resource = pytest.importorskip("resource")
    from opentimspy.opentims import _empty
    import sys
    scale = 1 if sys.platform == "darwin" else 1024  # ru_maxrss: bytes on macOS, KiB elsewhere
    before = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss * scale
    for _ in range(64):
        A = _empty(32 << 20, np.uint8)
        A[:] = 1  # touch every page
        del A
    grown = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss * scale - before
    assert grown < 512 << 20, f"peak RSS grew by {grown >> 20} MiB: freed memory is not returned"


def test_simd_levels_give_identical_results():
    import opentimspy
    levels = opentimspy.simd_levels_available()
    assert levels[0] == "baseline"
    saved = opentimspy.simd_level()[0]
    try:
        results = {}
        for level in levels:
            assert opentimspy.set_simd_level(level)
            assert opentimspy.simd_level()[0] == level
            with OpenTIMS(data_path) as D:
                X = D.query(D.frames["Id"], columns=("frame", "scan", "tof", "intensity"))
            results[level] = X
        for level in levels[1:]:
            for col in ("frame", "scan", "tof", "intensity"):
                assert np.array_equal(results[level][col], results["baseline"][col]), (level, col)
        assert not opentimspy.set_simd_level("no-such-level")
    finally:
        opentimspy.set_simd_level(saved)
