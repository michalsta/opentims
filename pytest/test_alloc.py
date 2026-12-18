"""Output arrays from opentimspy.opentims._empty_arrays: memory outside numpy's
allocator, marked for transparent huge pages only as far as free 2 MiB blocks
reach, populated up front as far as they will get huge pages, and kept for
reuse when they die (huge_page_budgets and MappingCache in opentims_pybind11.cpp)."""
import sys

import numpy as np
import pytest

import opentimspy
from opentimspy.opentims import _empty_arrays

cpp = opentimspy.opentimspy_cpp
MiB = 1 << 20
UNLIMITED = (1 << 64) - 1

BUDDYINFO = """\
Node 0, zone      DMA      0      0      0      0      0      0      0      0      1      2      2
Node 0, zone    DMA32   5143   2458   2391   2652   2208   1579    835    474    155      9      3
Node 0, zone   Normal   1026  17965  33775  28550  20147  11669   5754   1650    218     70     15
Node 1, zone   Normal      1      1      1      1      1      1      1      1      1      2      0
"""
# order 9 counts once, order 10 twice, every zone: (2 + 2*2) + (9 + 2*3) + (70 + 2*15) + 2 = 123 blocks
BLOCKS = 123
FREE = (BLOCKS - max(BLOCKS // 4, 16)) * 2 * MiB
MADVISE = "always defer defer+madvise [madvise] never"


@pytest.fixture(autouse=True)
def no_kept_memory():
    """Each test starts with no kept mappings, which would be reused unmarked,
    and with threaded extraction, for which memory is filled up front."""
    cpp.release_kept_memory()
    opentimspy.set_num_threads(4)
    yield
    opentimspy.set_num_threads(0)
    cpp.release_kept_memory()


@pytest.mark.parametrize("enabled", ["always madvise [never]", "", "garbage"])
def test_no_budgets_unless_huge_pages_enabled(enabled):
    assert cpp.huge_page_budgets_from(enabled, MADVISE, BUDDYINFO) == (0, 0)


def test_always_fills_free_blocks_but_never_marks():
    # Unmarked memory gets huge pages anyway; a mark would let faults compact.
    for defrag in (MADVISE, "[always] defer defer+madvise madvise never", "always [defer] defer+madvise madvise never"):
        assert cpp.huge_page_budgets_from("[always] madvise never", defrag, BUDDYINFO) == (0, FREE)


@pytest.mark.parametrize("defrag", ["always [defer] defer+madvise madvise never", "always defer defer+madvise madvise [never]"])
def test_mark_unlimited_when_faults_never_compact(defrag):
    # ... but only free blocks are filled up front
    assert cpp.huge_page_budgets_from("always [madvise] never", defrag, BUDDYINFO) == (UNLIMITED, FREE)
    assert cpp.huge_page_budgets_from("always [madvise] never", defrag, "") == (UNLIMITED, 0)


@pytest.mark.parametrize("defrag", ["[always] defer defer+madvise madvise never",
                                    "always defer [defer+madvise] madvise never",
                                    MADVISE])
def test_budgets_from_free_blocks(defrag):
    assert cpp.huge_page_budgets_from("always [madvise] never", defrag, BUDDYINFO) == (FREE, FREE)


def test_budgets_zero_when_few_free_blocks():
    few = "Node 0, zone   Normal   10 10 10 10 10 10 10 10 10 12 0\n"
    assert cpp.huge_page_budgets_from("always [madvise] never", MADVISE, few) == (0, 0)


def test_unknown_defrag_means_no_budgets():
    assert cpp.huge_page_budgets_from("always [madvise] never", "something [new]", BUDDYINFO) == (0, 0)


def test_budgets_count_dma_zone_holding_all_ram():
    # arm64: the DMA zone may hold all of RAM (with 4 KiB pages: 2 MiB huge pages, order 9)
    arm = "Node 0, zone      DMA     17     10    161    295    221    118     66     28     14    300     20\n"
    blocks = 300 + 2 * 20
    free = (blocks - blocks // 4) * 2 * MiB
    assert cpp.huge_page_budgets_from("always [madvise] never", MADVISE, arm, 4096, 2 * MiB) == (free, free)


@pytest.mark.parametrize("page, huge", [(16384, 32 * MiB), (65536, 512 * MiB)])
def test_no_budgets_without_4k_pages(page, huge):
    # With 16 KiB pages (Apple M1 under Asahi) huge pages cost more to fill than they gain.
    asahi = "Node 0, zone      DMA     17     10    161    295    221    118     66     28     14      7      3    334    50    9\n"
    for enabled in ("always [madvise] never", "[always] madvise never"):
        for defrag in (MADVISE, "always [defer] defer+madvise madvise never"):
            assert cpp.huge_page_budgets_from(enabled, defrag, asahi, page, huge) == (0, 0)


@pytest.mark.parametrize("page, huge", [(0, 2 * MiB), (4096, 0), (3000, 2 * MiB), (4096, 3 * MiB)])
def test_budgets_reject_odd_sizes(page, huge):
    assert cpp.huge_page_budgets_from("always [madvise] never", "always [defer] defer+madvise madvise never",
                                      BUDDYINFO, page, huge) == (0, 0)


def test_live_budgets_are_numbers():
    mark, fill = cpp.huge_page_budgets()
    assert mark >= 0 and 0 <= fill
    hp = cpp.huge_page_size()
    assert hp >= 4096 and hp & (hp - 1) == 0


# --- what the kernel sees (Linux) ---

linux_only = pytest.mark.skipif(sys.platform != "linux", reason="madvise and /proc/self/smaps are Linux")


def marked_bytes(arr):
    """Bytes of arr's memory in mappings flagged hg (MADV_HUGEPAGE) in /proc/self/smaps."""
    lo = arr.ctypes.data
    hi = lo + arr.nbytes
    total = 0
    cur = None
    with open("/proc/self/smaps") as f:
        for line in f:
            head = line.split(maxsplit=1)[0]
            if "-" in head and not head.endswith(":"):
                a, b = (int(x, 16) for x in head.split("-"))
                cur = (max(a, lo), min(b, hi))
            elif head == "VmFlags:" and cur is not None and cur[1] > cur[0]:
                if "hg" in line.split()[1:]:
                    total += cur[1] - cur[0]
    return total


def resident_bytes(arr, nbytes=None):
    """Bytes of the pages of arr's memory (up to nbytes) that are backed, by mincore(2)."""
    import ctypes
    import mmap
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mincore.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
    page = mmap.PAGESIZE
    lo = arr.ctypes.data // page * page
    hi = arr.ctypes.data + (arr.nbytes if nbytes is None else nbytes)
    n = (hi - lo + page - 1) // page
    vec = (ctypes.c_ubyte * n)()
    assert libc.mincore(lo, n * page, vec) == 0, ctypes.get_errno()
    return sum(v & 1 for v in vec) * page


@linux_only
def test_hint_covers_exactly_the_bytes_reported():
    hp = cpp.huge_page_size()
    arr, hinted, filled = cpp.empty_array(8 * hp // 4, np.dtype(np.uint32), 2 * hp, 0)
    if hinted == 0:
        pytest.skip("kernel without transparent huge pages")
    assert hinted == 2 * hp and filled == 0
    assert arr.ctypes.data % hp == 0
    assert marked_bytes(arr) == 2 * hp
    assert resident_bytes(arr) == 0


@linux_only
def test_fill_backs_marked_memory_up_front():
    hp = cpp.huge_page_size()
    arr, hinted, filled = cpp.empty_array(8 * hp, np.dtype(np.uint8), 3 * hp, UNLIMITED)
    if hinted == 0:
        pytest.skip("kernel without transparent huge pages")
    # filled as far as marked, no further
    assert hinted == filled == 3 * hp
    assert resident_bytes(arr, 3 * hp) == 3 * hp
    assert resident_bytes(arr) == 3 * hp


@linux_only
def test_no_fill_for_one_thread():
    # a single extraction thread races with nobody
    hp = cpp.huge_page_size()
    opentimspy.set_num_threads(1)
    arr, hinted, filled = cpp.empty_array(8 * hp, np.dtype(np.uint8), 3 * hp, UNLIMITED)
    assert filled == 0
    assert resident_bytes(arr) == 0


@linux_only
def test_fill_without_mark():
    # enabled=always: no hint budget, memory filled as far as the fill budget goes
    hp = cpp.huge_page_size()
    arr, hinted, filled = cpp.empty_array(8 * hp, np.dtype(np.uint8), 0, 2 * hp)
    assert hinted == 0 and marked_bytes(arr) == 0
    assert filled == 2 * hp
    assert resident_bytes(arr) == 2 * hp


@linux_only
def test_no_hint_without_budget():
    arr, hinted, filled = cpp.empty_array(8 * cpp.huge_page_size() // 8, np.dtype(np.double), 0, 0)
    assert hinted == filled == 0
    assert marked_bytes(arr) == 0
    assert resident_bytes(arr) == 0


@linux_only
def test_mid_size_arrays_get_own_unmarked_mapping():
    # 4 MiB up to two huge pages: an own mapping (not malloc's, which some glibc builds mark), unmarked
    arr, hinted, filled = cpp.empty_array(5 * MiB, np.dtype(np.uint8), 0, 0)
    arr[:] = 1
    assert hinted == filled == 0 and marked_bytes(arr) == 0
    assert arr.ctypes.data % 4096 == 0


@linux_only
def test_small_arrays_never_hinted():
    arr, hinted, filled = cpp.empty_array(1000, np.dtype(np.uint32), UNLIMITED, UNLIMITED)
    assert hinted == filled == 0
    del arr
    assert cpp.release_kept_memory() == 0  # malloc's, not kept


@linux_only
def test_one_budget_shared_by_all_arrays(monkeypatch):
    hp = cpp.huge_page_size()
    monkeypatch.setattr(cpp, "huge_page_budgets", lambda: (6 * hp, 5 * hp))
    arrays = _empty_arrays([(4 * hp // 4, np.uint32, "C")] * 3)
    marked = [marked_bytes(a) for a in arrays]
    if sum(marked) == 0:
        pytest.skip("kernel without transparent huge pages")
    assert marked == [4 * hp, 2 * hp, 0]
    assert [resident_bytes(a) for a in arrays] == [4 * hp, hp, 0]


@linux_only
def test_dead_arrays_memory_reused_backed():
    hp = cpp.huge_page_size()
    arr, _, _ = cpp.empty_array(5 * hp, np.dtype(np.uint8), 0, 0)
    arr[:] = 1
    addr = arr.ctypes.data
    del arr
    # a little smaller still fits; it takes no budget, and needs no page faults
    again, hinted, filled = cpp.empty_array(5 * hp - 12345, np.dtype(np.uint8), UNLIMITED, UNLIMITED)
    assert again.ctypes.data == addr
    assert hinted == filled == 0
    assert resident_bytes(again) == again.nbytes // 4096 * 4096 + 4096 * (again.nbytes % 4096 != 0)
    # far smaller does not take it
    small, _, _ = cpp.empty_array(2 * hp, np.dtype(np.uint8), 0, 0)
    del again
    other, _, _ = cpp.empty_array(2 * hp, np.dtype(np.uint8), 0, 0)
    assert other.ctypes.data != addr


@linux_only
def test_kept_memory_bounded():
    hp = cpp.huge_page_size()
    if hp > 2 * MiB:
        pytest.skip("limits are set for 2 MiB huge pages")
    big = cpp.empty_array(40 * MiB, np.dtype(np.uint8), 0, 0)[0]
    del big
    assert cpp.release_kept_memory() == 0  # over 32 MiB: unmapped at once
    arrays = [cpp.empty_array(30 * MiB, np.dtype(np.uint8), 0, 0)[0] for _ in range(6)]
    del arrays
    assert cpp.release_kept_memory() == 128 * MiB // (30 * MiB) * 30 * MiB
    assert cpp.release_kept_memory() == 0


def test_arrays_usable_and_released():
    arrays = _empty_arrays([(5 * MiB, np.uint32, "C"), ((MiB, 4), np.uint32, "F"), (0, np.double, "C")])
    assert [a.shape for a in arrays] == [(5 * MiB,), (MiB, 4), (0,)]
    assert arrays[1].flags.f_contiguous
    for a in arrays:
        a[...] = 3
        assert a.flags.writeable and np.all(a == 3)


# --- modes (opentimspy.set_huge_pages; huge_page_plan in huge_pages.h) ---


@pytest.fixture
def restore_mode():
    yield
    opentimspy.set_huge_pages("auto")


def test_mode_default_and_switching(restore_mode):
    assert opentimspy.huge_pages_mode() == "auto"
    for mode in ("on", "off", "auto", "ON", "Off"):
        opentimspy.set_huge_pages(mode)
        assert opentimspy.huge_pages_mode() == mode.lower()
    opentimspy.set_huge_pages(True)
    assert opentimspy.huge_pages_mode() == "on"
    opentimspy.set_huge_pages(False)
    assert opentimspy.huge_pages_mode() == "off"
    with pytest.raises(ValueError):
        opentimspy.set_huge_pages("sometimes")
    assert opentimspy.huge_pages_mode() == "off"


def test_off_plans_nothing(restore_mode):
    opentimspy.set_huge_pages("off")
    assert cpp.huge_page_budgets() == (0, 0)


@pytest.mark.parametrize("threads", [1, 2, 4])
def test_auto_marks_free_blocks_without_filling_for_few_threads(threads):
    assert cpp.huge_page_plan_from("auto", "always [madvise] never", MADVISE, BUDDYINFO, threads) == (FREE, 0)


@pytest.mark.parametrize("threads", [5, 8, 64])
def test_auto_leaves_memory_alone_for_many_threads(threads):
    assert cpp.huge_page_plan_from("auto", "always [madvise] never", MADVISE, BUDDYINFO, threads) == (0, 0)


def test_on_marks_regardless_and_fills_for_many_threads():
    assert cpp.huge_page_plan_from("on", "always [madvise] never", MADVISE, "", 1) == (UNLIMITED, 0)
    assert cpp.huge_page_plan_from("on", "always [madvise] never", MADVISE, "", 8) == (UNLIMITED, UNLIMITED)


@pytest.mark.parametrize("mode", ["auto", "on"])
def test_always_fills_free_blocks_in_any_mode(mode):
    assert cpp.huge_page_plan_from(mode, "[always] madvise never", MADVISE, BUDDYINFO, 8) == (0, FREE)


@pytest.mark.parametrize("mode", ["auto", "on", "off"])
def test_query_results_same_in_every_mode(mode, restore_mode):
    import pathlib
    path = pathlib.Path(__file__).parent / "test.d"
    opentimspy.set_huge_pages("auto")
    with opentimspy.OpenTIMS(path) as D:
        ref = D.query(columns=("frame", "scan", "tof", "intensity"))
    opentimspy.set_huge_pages(mode)
    with opentimspy.OpenTIMS(path) as D:
        got = D.query(columns=("frame", "scan", "tof", "intensity"))
        n = len(ref["tof"])
        own = {c: np.empty(n, dtype=np.uint32) for c in ("frame", "scan", "tof", "intensity")}
        D.query(columns=own)
    for c in ref:
        assert np.array_equal(ref[c], got[c]) and np.array_equal(ref[c], own[c])
