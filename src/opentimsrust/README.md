# opentimsrust

Rust bindings to [OpenTIMS](https://github.com/michalsta/opentims), an open-source
reader for Bruker timsTOF data: `.d` folders holding `analysis.tdf` (an SQLite database
of metadata) and `analysis.tdf_bin` (zstd-compressed frame data).

The OpenTIMS C++ core is compiled into the crate (a C++20 compiler is needed). SQLite
and zstd come from the `libsqlite3-sys` and `zstd-sys` crates, so a program that also
uses `rusqlite` or `zstd` links a single copy of each.

```rust
use opentimsrust::{Columns, OpenTims};

let ot = OpenTims::open("sample.d")?;
println!("{} frames, {} peaks", ot.num_frames(), ot.num_peaks_total());

// Peaks of frames 1..=10, by columns; columns not asked for stay empty.
let ids: Vec<u32> = (1..=10).collect();
let peaks = ot.query(&ids, Columns::SCAN | Columns::MZ | Columns::INTENSITY)?;
for i in 0..peaks.len() {
    println!("{} {} {}", peaks.scan[i], peaks.mz[i], peaks.intensity[i]);
}
```

What is there:

- `OpenTims::open` / `OpenOptions` (converter choice, pressure compensation);
- frame metadata: `frames()`, `frame(id)`, `min_frame_id()`, `max_frame_id()`, ...;
- extraction of any subset of the columns frame, scan, tof, intensity, mz,
  inv_ion_mobility and retention_time: `query`, `query_slice`, `query_all`, or into
  your own buffers with `extract_into`; multithreaded (`set_num_threads`).
  `intensity` is corrected to a 100 ms accumulation time; `Columns::RAW_INTENSITY`
  (not part of `Columns::ALL`) gives the counts as stored;
- `frames_tic()`, `sum_intensity_in_tof_ranges(...)`;
- `for_each_peak` / `try_for_each_peak`: visit the peaks of a frame without storing them;
- the converters: `tof_to_mz`, `mz_to_tof`, `scan_to_inv_mobility`, `inv_mobility_to_scan`;
- threads of your own: `OpenTims` is `Send` and `Sync`, so threads may share one
  handle; give each a `Workspace` and use `extract_into_with` / `for_each_peak_with`,
  which decode on the calling thread with the workspace's buffer and zstd context.

## m/z and inverse ion mobility

By default these come from OpenTIMS' open-source approximations of Bruker's
calibration. For Bruker's own conversion, load its proprietary `timsdata` library
(shipped by the `opentims_bruker_bridge` Python package, not here) before opening:

```rust
opentimsrust::setup_bruker("/path/to/libtimsdata.so")?;
```

## Features

- `bundled-sqlite` (default): build SQLite from source; without it, the system
  library is linked.
- `system-zstd`: link the system libzstd instead of building zstd.

## Tests

`cargo test` runs against `pytest/test.d`, the small dataset the Python and R suites
use (reached through the `tests/test.d` symlink), and checks the values pinned by
`pytest/test_opensource.py`.

`cargo run --example summary -- sample.d` prints a summary of a dataset.
