"""Output arrays from opentimspy.opentims._empty_arrays: memory outside numpy's
allocator, marked for transparent huge pages only as far as free 2 MiB blocks
reach (huge_page_budget in opentims_pybind11.cpp)."""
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


@pytest.mark.parametrize("enabled", ["[always] madvise never", "always madvise [never]", "", "garbage"])
def test_budget_zero_unless_enabled_is_madvise(enabled):
    assert cpp.huge_page_budget_from(enabled, "always defer defer+madvise [madvise] never", BUDDYINFO) == 0


@pytest.mark.parametrize("defrag", ["always [defer] defer+madvise madvise never", "always defer defer+madvise madvise [never]"])
def test_budget_unlimited_when_faults_never_compact(defrag):
    assert cpp.huge_page_budget_from("always [madvise] never", defrag, "") == UNLIMITED


@pytest.mark.parametrize("defrag", ["[always] defer defer+madvise madvise never",
                                    "always defer [defer+madvise] madvise never",
                                    "always defer defer+madvise [madvise] never"])
def test_budget_from_free_blocks(defrag):
    spare = max(BLOCKS // 4, 16)
    assert cpp.huge_page_budget_from("always [madvise] never", defrag, BUDDYINFO) == (BLOCKS - spare) * 2 * MiB


def test_budget_zero_when_few_free_blocks():
    few = "Node 0, zone   Normal   10 10 10 10 10 10 10 10 10 12 0\n"
    assert cpp.huge_page_budget_from("always [madvise] never", "always defer defer+madvise [madvise] never", few) == 0


def test_budget_unknown_defrag_is_zero():
    assert cpp.huge_page_budget_from("always [madvise] never", "something [new]", BUDDYINFO) == 0


def test_budget_counts_dma_zone_holding_all_ram():
    # arm64: the DMA zone may hold all of RAM (with 4 KiB pages: 2 MiB huge pages, order 9)
    arm = "Node 0, zone      DMA     17     10    161    295    221    118     66     28     14    300     20\n"
    blocks = 300 + 2 * 20
    assert cpp.huge_page_budget_from("always [madvise] never", "always defer defer+madvise [madvise] never",
                                     arm, 4096, 2 * MiB) == (blocks - blocks // 4) * 2 * MiB


@pytest.mark.parametrize("page, huge", [(16384, 32 * MiB), (65536, 512 * MiB)])
def test_no_budget_without_4k_pages(page, huge):
    # With 16 KiB pages (Apple M1 under Asahi) huge pages cost more to fill than they gain.
    asahi = "Node 0, zone      DMA     17     10    161    295    221    118     66     28     14      7      3    334    50    9\n"
    for defrag in ("always defer defer+madvise [madvise] never", "always [defer] defer+madvise madvise never"):
        assert cpp.huge_page_budget_from("always [madvise] never", defrag, asahi, page, huge) == 0


@pytest.mark.parametrize("page, huge", [(0, 2 * MiB), (4096, 0), (3000, 2 * MiB), (4096, 3 * MiB)])
def test_budget_rejects_odd_sizes(page, huge):
    assert cpp.huge_page_budget_from("always [madvise] never", "always [defer] defer+madvise madvise never",
                                     BUDDYINFO, page, huge) == 0


def test_live_budget_is_a_number():
    assert cpp.huge_page_budget() >= 0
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


@linux_only
def test_hint_covers_exactly_the_bytes_reported():
    hp = cpp.huge_page_size()
    arr, hinted = cpp.empty_array(8 * hp // 4, np.dtype(np.uint32), 2 * hp)
    if hinted == 0:
        pytest.skip("kernel without transparent huge pages")
    assert hinted == 2 * hp
    assert arr.ctypes.data % hp == 0
    assert marked_bytes(arr) == 2 * hp


@linux_only
def test_no_hint_without_budget():
    arr, hinted = cpp.empty_array(8 * cpp.huge_page_size() // 8, np.dtype(np.double), 0)
    assert hinted == 0
    assert marked_bytes(arr) == 0


@linux_only
def test_mid_size_arrays_get_own_unmarked_mapping():
    # 4 MiB up to two huge pages: an own mapping (not malloc's, which some glibc builds mark), unmarked
    arr, hinted = cpp.empty_array(5 * MiB, np.dtype(np.uint8), 0)
    arr[:] = 1
    assert hinted == 0 and marked_bytes(arr) == 0
    assert arr.ctypes.data % 4096 == 0


@linux_only
def test_small_arrays_never_hinted():
    arr, hinted = cpp.empty_array(1000, np.dtype(np.uint32), UNLIMITED)
    assert hinted == 0


@linux_only
def test_one_budget_shared_by_all_arrays(monkeypatch):
    hp = cpp.huge_page_size()
    monkeypatch.setattr(cpp, "huge_page_budget", lambda: 6 * hp)
    arrays = _empty_arrays([(4 * hp // 4, np.uint32, "C")] * 3)
    marked = [marked_bytes(a) for a in arrays]
    if sum(marked) == 0:
        pytest.skip("kernel without transparent huge pages")
    assert marked == [4 * hp, 2 * hp, 0]


def test_arrays_usable_and_released():
    arrays = _empty_arrays([(5 * MiB, np.uint32, "C"), ((MiB, 4), np.uint32, "F"), (0, np.double, "C")])
    assert [a.shape for a in arrays] == [(5 * MiB,), (MiB, 4), (0,)]
    assert arrays[1].flags.f_contiguous
    for a in arrays:
        a[...] = 3
        assert a.flags.writeable and np.all(a == 3)
