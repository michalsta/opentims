"""OpenTIMS.sum_intensity_in_tof_ranges, against query() and numpy."""
from pathlib import Path

import numpy as np
import pytest

import opentimspy
from opentimspy import OpenTIMS, conversion_method

data_path = Path(__file__).parent / "test.d"


@pytest.fixture(scope="module")
def D():
    with OpenTIMS(data_path, cm=conversion_method.OpenSource) as dataset:
        yield dataset


@pytest.fixture(params=[1, 4])
def threads(request):
    opentimspy.set_num_threads(request.param)
    yield request.param
    opentimspy.set_num_threads(0)  # back to all detected cores


def reference(D, frames, tof_start, tof_stop, min_intensity):
    """What the method should return, from query() and numpy."""
    out = np.zeros((len(frames), tof_start.shape[0], 2), dtype=np.uint64)
    for k, frame in enumerate(frames):
        peaks = D.query(frame, columns=("scan", "tof", "intensity"))
        scan, tof, intensity = peaks["scan"], peaks["tof"].astype(np.int64), peaks["intensity"].astype(np.uint64)
        for r in range(tof_start.shape[0]):
            inside = (tof >= tof_start[r, scan]) & (tof < tof_stop[r, scan])
            out[k, r, 1] = intensity[inside].sum(dtype=np.uint64)
            out[k, r, 0] = intensity[inside & (intensity >= min_intensity)].sum(dtype=np.uint64)
    return out


def random_ranges(D, n_regions, seed):
    rng = np.random.default_rng(seed)
    n_scans = D.max_scan + 1
    peaks = D.query(D.frames["Id"], columns=("tof",))
    lo, hi = int(peaks["tof"].min()), int(peaks["tof"].max())
    a = rng.integers(lo - 10, hi + 10, size=(n_regions, n_scans))
    b = rng.integers(lo - 10, hi + 10, size=(n_regions, n_scans))
    return np.minimum(a, b), np.maximum(a, b)


@pytest.mark.parametrize("min_intensity", [0, 1, 9.5, 50, 10**12])
def test_matches_query_and_numpy(D, threads, min_intensity):
    frames = D.frames["Id"]
    tof_start, tof_stop = random_ranges(D, 3, seed=1)
    got = D.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop, min_intensity)
    assert got.dtype == np.uint64
    assert got.shape == (len(frames), 3, 2)
    assert np.array_equal(got, reference(D, frames, tof_start, tof_stop, min_intensity))


def test_full_range_sums_every_peak(D, threads):
    frames = D.frames["Id"]
    n_scans = D.max_scan + 1
    start = np.zeros((1, n_scans), dtype=np.int64)
    stop = np.full((1, n_scans), np.iinfo(np.int64).max)
    got = D.sum_intensity_in_tof_ranges(frames, start, stop)
    for k, frame in enumerate(frames):
        total = D.query(frame, columns="intensity")["intensity"].sum(dtype=np.uint64)
        assert got[k, 0, 0] == got[k, 0, 1] == total


def test_empty_ranges_and_regions_that_overlap(D):
    frames = D.frames["Id"]
    tof_start, tof_stop = random_ranges(D, 2, seed=2)
    tof_start[1], tof_stop[1] = tof_stop[0], tof_start[0]   # start >= stop: empty everywhere
    got = D.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop)
    assert not got[:, 1].any()
    both = np.vstack([tof_start[:1], tof_start[:1]]), np.vstack([tof_stop[:1], tof_stop[:1]])
    twice = D.sum_intensity_in_tof_ranges(frames, *both)
    assert np.array_equal(twice[:, 0], twice[:, 1])
    assert np.array_equal(twice[:, 0], got[:, 0])


def test_repeated_and_unordered_frames(D):
    frames = D.frames["Id"]
    tof_start, tof_stop = random_ranges(D, 2, seed=3)
    once = D.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop, 5)
    order = np.r_[frames[::-1], frames[:2]]
    again = D.sum_intensity_in_tof_ranges(order, tof_start, tof_stop, 5)
    position = {int(f): k for k, f in enumerate(frames)}
    assert np.array_equal(again, once[[position[int(f)] for f in order]])


def test_more_columns_than_scans_is_fine(D):
    frames = D.frames["Id"]
    tof_start, tof_stop = random_ranges(D, 1, seed=4)
    pad = np.zeros((1, 7), dtype=np.int64)
    padded = D.sum_intensity_in_tof_ranges(frames, np.hstack([tof_start, pad]), np.hstack([tof_stop, pad]))
    assert np.array_equal(padded, D.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop))


def test_bad_arguments(D):
    frames = D.frames["Id"]
    tof_start, tof_stop = random_ranges(D, 1, seed=5)
    with pytest.raises(ValueError, match="two-dimensional"):
        D.sum_intensity_in_tof_ranges(frames, tof_start[0], tof_stop[0])
    with pytest.raises(ValueError, match="same shape"):
        D.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop[:, :-1])
    with pytest.raises(TypeError, match="integers"):
        D.sum_intensity_in_tof_ranges(frames, tof_start.astype(float), tof_stop)
    with pytest.raises(ValueError, match="cover only"):
        D.sum_intensity_in_tof_ranges(frames, tof_start[:, :1], tof_stop[:, :1])
    with pytest.raises(ValueError, match="nonnegative"):
        D.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop, -1)
    with pytest.raises(IndexError, match="No such frame"):
        D.sum_intensity_in_tof_ranges([D.max_frame + 1], tof_start, tof_stop)


def test_no_frames(D):
    tof_start, tof_stop = random_ranges(D, 2, seed=6)
    got = D.sum_intensity_in_tof_ranges([], tof_start, tof_stop)
    assert got.shape == (0, 2, 2) and got.dtype == np.uint64
