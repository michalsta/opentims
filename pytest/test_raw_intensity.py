"""The raw_intensity column: intensities as stored, without the AccumulationTime correction."""
import contextlib
import shutil
import sqlite3
from pathlib import Path

import numpy as np
import pytest

import opentimspy
from opentimspy import OpenTIMS, all_columns, conversion_method, extra_columns

data_path = Path(__file__).parent / "test.d"


@pytest.fixture(scope="module")
def ot():
    with OpenTIMS(data_path, cm=conversion_method.OpenSource) as handle:
        yield handle


@pytest.fixture(scope="module")
def ot_varied(tmp_path_factory):
    """test.d with AccumulationTime 40 ms in frame 1 and 137.5 ms in frame 2."""
    target = tmp_path_factory.mktemp("raw") / "varied.d"
    shutil.copytree(data_path, target)
    with contextlib.closing(sqlite3.connect(target / "analysis.tdf")) as conn, conn:
        conn.execute("UPDATE Frames SET AccumulationTime = 40 WHERE Id = 1")
        conn.execute("UPDATE Frames SET AccumulationTime = 137.5 WHERE Id = 2")
    with OpenTIMS(target, cm=conversion_method.OpenSource) as handle:
        yield handle


def corrected(raw, accumulation_time):
    # As the library: unfused multiply, + 0.5, truncate; values here stay far from the clamps.
    return np.floor(raw.astype(np.float64) * (100.0 / accumulation_time) + 0.5).astype(np.uint32)


def test_not_in_the_default_columns():
    assert "raw_intensity" not in all_columns
    assert "raw_intensity" in extra_columns
    assert opentimspy.column_to_dtype["raw_intensity"] == np.uint32
    assert "raw_intensity" in opentimspy.available_columns


def test_default_query_unchanged(ot):
    assert tuple(ot.query(1)) == all_columns


def test_equals_intensity_at_100ms(ot):
    X = ot.query(columns=("intensity", "raw_intensity"))
    assert X["raw_intensity"].dtype == np.uint32
    np.testing.assert_array_equal(X["raw_intensity"], X["intensity"])


@pytest.mark.parametrize("threads", [1, 4])
def test_raw_against_corrected(ot_varied, threads):
    opentimspy.set_num_threads(threads)
    try:
        for frame, acc in ((1, 40.0), (2, 137.5)):
            X = ot_varied.query(frame, columns=("tof", "intensity", "raw_intensity"))
            assert not np.array_equal(X["raw_intensity"], X["intensity"])
            np.testing.assert_array_equal(X["intensity"], corrected(X["raw_intensity"], acc))
        both = ot_varied.query(columns=("frame", "raw_intensity", "intensity"))
        alone = ot_varied.query(columns="raw_intensity")
        assert list(alone) == ["raw_intensity"]
        np.testing.assert_array_equal(alone["raw_intensity"], both["raw_intensity"])
        # The other columns do not depend on whether raw intensities are asked for.
        plain = ot_varied.query()
        with_raw = ot_varied.query(columns=all_columns + ("raw_intensity",))
        for c in all_columns:
            np.testing.assert_array_equal(plain[c], with_raw[c])
    finally:
        opentimspy.set_num_threads(0)


def test_user_provided_arrays(ot_varied):
    n = ot_varied.peaks_per_frame_cnts([1, 2])
    raw = np.zeros(n, dtype=np.uint32)
    X = ot_varied.query([1, 2], columns={"raw_intensity": raw})
    assert X["raw_intensity"] is raw
    np.testing.assert_array_equal(raw, ot_varied.query([1, 2], columns="raw_intensity")["raw_intensity"])
    with pytest.raises(TypeError):
        ot_varied.query([1, 2], columns={"raw_intensity": np.zeros(n, dtype=np.float64)})


def test_separate_frames(ot_varied):
    sep = ot_varied.get_separate_frames([2, 1], columns=("raw_intensity", "intensity"))
    for frame in (1, 2):
        X = ot_varied.query(frame, columns=("raw_intensity", "intensity"))
        assert set(sep[frame]) == {"raw_intensity", "intensity"}
        np.testing.assert_array_equal(sep[frame]["raw_intensity"], X["raw_intensity"])
        np.testing.assert_array_equal(sep[frame]["intensity"], X["intensity"])


def test_handle_slice_and_keyword_default(ot_varied):
    h = ot_varied.handle
    n = h.no_peaks_in_slice(1, 3, 1)
    empty_u = np.empty(0, dtype=np.uint32)
    empty_d = np.empty(0, dtype=np.float64)
    raw = np.zeros(n, dtype=np.uint32)
    h.extract_frames_slice(1, 3, 1, empty_u, empty_u, empty_u, empty_u, empty_d, empty_d, empty_d,
                           raw_intensity=raw)
    np.testing.assert_array_equal(raw, ot_varied.query([1, 2], columns="raw_intensity")["raw_intensity"])
    # Without the keyword, as before it existed.
    intensity = np.zeros(n, dtype=np.uint32)
    h.extract_frames(np.array([1, 2], dtype=np.uint32), empty_u, empty_u, empty_u, intensity,
                     empty_d, empty_d, empty_d)
    np.testing.assert_array_equal(intensity, ot_varied.query([1, 2], columns="intensity")["intensity"])
