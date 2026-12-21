# Changelog

All notable changes to OpenTIMS: the C++ core (opentims++), the Python
package (opentimspy) and the R package (opentimsr), which share one version
number. R versions carry no pre-release suffix, so 1.2.0b4 was opentimsr 1.2.0.

Each release's section becomes the notes of its GitHub release, and
`src/opentimsr/NEWS.md` points here, so R's `news()` shows it too.

## 1.3.0 (unreleased)

### Rust

- New: `opentimsrust`, Rust bindings in `src/opentimsrust`. The core is
  compiled into the crate, with the frame decoder's runtime SIMD dispatch on
  x86 with GCC or Clang, as in the Python module; SQLite and zstd come from
  `libsqlite3-sys` and `zstd-sys`. Covers opening datasets (converter choice, pressure
  compensation), frame metadata, multithreaded extraction of any column
  subset into new or caller-provided buffers, per-frame TIC,
  `sum_intensity_in_tof_ranges`, per-frame peak visitors, the four
  converters, and Bruker's library through `setup_bruker`. `OpenTims` is
  `Send` and `Sync`: threads may share one handle. For threads of the
  caller's own, `Workspace` holds a decompression buffer and zstd context, and
  `extract_into_with` and `for_each_peak_with` decode on the calling thread
  with it.
- `Columns::RAW_INTENSITY` (`Peaks::raw_intensity`, `PeakBuffers::raw_intensity`):
  intensities as stored, without the accumulation-time correction. Not part of
  `Columns::ALL`.

### Core

- A `raw_intensities` column: intensities as stored, without the correction to
  a 100 ms accumulation time (raw * 100 / AccumulationTime, rounded) that
  `intensities` has, which makes intensities of frames with different
  accumulation times comparable but is not the detector's count. Either, both
  or neither may be extracted; with both, each peak is decoded once. Requested
  through `PeakColumns`, a struct of output columns (`TimsDataHandle::FrameOutput`
  is now its alias, with the new member last, so brace-initialisation by
  position still compiles), by new overloads `extract_frames(ids, n, columns)`
  and `TimsFrame::save_to_buffs(columns, buffer, ctx)`, and by
  `decode_frames`. The existing signatures are unchanged.

- A `TimsDataHandle` may be used by several threads at once for extraction,
  `per_frame_TIC`, `sum_intensity_in_tof_ranges` and conversion. Before,
  single-threaded extraction and `per_frame_TIC` decoded with one buffer and
  zstd context per handle, so concurrent calls corrupted each other's output.
  Now the first such call borrows the handle's scratch and concurrent ones
  decode with their own; `per_frame_TIC` always uses its own, and no longer
  allocates a decompression buffer per frame.

- `TimsFrame::for_each_peak(visit, buffer, ctx)` calls `visit(scan, tof,
  intensity)` for every peak of a frame without storing the peaks, for
  reductions (sums, histograms, filters) that would otherwise extract whole
  frames first. Thread-safe like the `save_to_buffs` overload taking a
  buffer; values are exactly the extracted ones, intensities corrected.
  Frame decoding is now built on it, so the decompressed layout is read in
  one place.
- `TimsDataHandle::for_each_frame(ids, n, visit, before_visiting)` runs a
  function on many frames on the opentims worker threads, each with its own
  decompression buffer and zstd context. Threads take frames in the order
  given, so sorted ids read `analysis.tdf_bin` nearly sequentially. `visit` is
  told which worker runs it, and the optional `before_visiting` how many there
  are, so that per-thread scratch memory can live in a vector rather than in
  a `thread_local`, which crashes MinGW builds (R's on Windows) when the
  threads exit. Parallel extraction uses the same machinery.
- `TimsDataHandle::sum_intensity_in_tof_ranges` sums intensities, per frame,
  over per-scan TOF ranges (several regions in one pass), both over all peaks
  and over peaks at or above an intensity threshold. A region's peaks in a scan
  are found by a branchless binary search, so the cost hardly grows with the
  number of regions, and narrow regions' peaks are summed directly.
- Reading frames is faster in x86 builds made with GCC: the intensity
  correction no longer calls libm's `fmax` and `fmin` for every peak. The
  values read are unchanged.
- Faster extraction. Frames are decoded in L1-sized chunks with vector
  kernels written in intrinsics for x86 (SSE2 to AVX-512) and AArch64, so
  speed no longer depends on what a compiler's auto-vectoriser makes of a
  loop: byte-plane un-shuffling, TOF running sums, the intensity correction
  (without its clamps whenever the factor and the chunk's largest value
  cannot reach them; on AArch64 by saturating conversions, clamps included)
  and the open-source TOF to m/z conversion. On x86 with GCC or Clang the
  kernels are also built for x86-64-v2, v3 and v4, and the
  best level the CPU supports is picked at run time
  (`OPENTIMS_SIMD_LEVEL=baseline`, `v2`, `v3` or `v4` forces one). With the
  open-source converters (or Bruker's with lookup tables), m/z is converted
  while each chunk is still in cache, 1/K0 once per scan rather than per
  peak, and every column is written once. Every level gives the same values.
- Results are now the same bits on every platform and build: no multiply is
  fused with the following add into an FMA (on ARM, or x86 built with FMA,
  compilers used to fuse some of them, depending on flags and build path), in
  the open-source m/z and 1/K0 converters or in the intensity correction.
  Before, ARM's m/z and 1/K0 differed from x86's by about an ULP and, very
  rarely, an intensity by one. Fusing would gain under 1% (measured on Alder
  Lake, Tiger Lake and M1). The converters' double-input calls are now
  vectorised too.
- The bundled zstd decoder (Python wheels, and C++ builds without a system
  zstd) reads Huffman-coded literals faster: its loop takes the bit count
  for the next input bytes before the last symbol's shift rather than after
  it, a shorter dependency chain. Decoding frames is about 6% faster with
  GCC builds on Alder Lake and Tiger Lake, within 1% of zstd's x86 assembly,
  which the bundled decoder still leaves out. Clang builds and ARM gain
  under 1%. The R package uses the system zstd as before.
- Large extractions (48 MiB of output or more, `OPENTIMS_STREAM_MIN_BYTES`
  overrides) into memory written before write their columns with stores
  that bypass the caches, as on x86 an ordinary store first reads the line
  it overwrites; not into fresh memory, where that loses, nor on Windows
  yet. Extracting all columns of a whole dataset is about 2x faster on 6-8
  threads (Alder Lake, Tiger Lake), 15-25% faster single-threaded.
- Threaded extraction no longer zeroes a buffer for the largest frame per
  thread and call.
- On Linux, `extract_frames` and `extract_frames_slice` give callers' own
  output columns of 32 MiB or more transparent huge pages, where the kernel
  hands them out on request (`enabled=madvise`, the common default) and has
  free ones at hand (`/proc/buddyinfo`), so that nothing waits for memory to
  be compacted. With 1-2 extraction threads this made whole-dataset
  extraction 24-37% faster (i7-11850H); with more than 4 threads, where
  memory bandwidth decides, ordinary pages were faster and memory is left
  alone. Memory contents are never changed. `set_huge_pages_mode()` chooses
  `HugePagesMode::Auto` (default), `On` (mark whatever the thread count and
  free memory, filling ahead above 4 threads) or `Off`; so does the
  environment variable `OPENTIMS_HUGE_PAGES=auto|on|off` (`huge_pages.h`).

### Python

- A `raw_intensity` column: intensities as stored, without the correction to
  a 100 ms accumulation time that `intensity` has. Given only on request
  (`columns=(..., "raw_intensity")`), by `query`, `query_iter`, `rt_query` and
  `get_separate_frames`: it is not in `all_columns`, the default selection,
  but in the new `extra_columns`, and in `available_columns` and
  `column_to_dtype`.
- `opentimspy.simd_level()`, `simd_levels_available()` and
  `set_simd_level(name)` report and choose the decoder's instruction set
  level.
- Requires Python 3.10 or later: Python 3.9, past its end of life since
  October 2025, is no longer supported or tested. (Wheels for it were
  already not built.)
- `OpenTIMS.sum_intensity_in_tof_ranges(frames, tof_start, tof_stop,
  min_intensity=0)` exposes that reduction: (regions, scans) integer arrays of
  half-open TOF ranges in, a (frames, regions, 2) `uint64` array of sums out.
  Each frame is decompressed once for all regions, in parallel with the GIL
  released, and no peak is stored - several times faster, and far lighter on
  memory, than `query` followed by numpy.
- `query`, `frame_arrays` and `frame_arrays_slice` allocate their large
  output arrays as memory mappings of their own, rather than through numpy.
  On Linux numpy marks large arrays for transparent huge pages (as does
  glibc's `malloc` in some distributions, e.g. Fedora 45), and under the
  kernel's default `defrag=madvise` filling them stalled on memory compaction
  and reclaim whenever RAM was fragmented: extracting a whole dataset ran
  2-6x slower, and evicted cached data files. With 4 KiB pages the arrays are
  still marked as far as free huge pages reach, as huge pages speed up
  random access to them afterwards; with larger pages (e.g. Apple silicon
  under Asahi Linux) they are not, as there filling huge pages cost more than
  they gained. The arrays are ordinary numpy arrays as before.
- Output arrays follow the same huge pages modes as the core, set by
  `opentimspy.set_huge_pages("auto" | "on" | "off")` (or `True`/`False`) or
  `OPENTIMS_HUGE_PAGES`; `opentimspy.huge_pages_mode()` reports it. By default
  arrays are marked only for extraction on up to 4 threads (see Core). From 8
  threads, marked arrays made threads race to fault the same huge pages (the
  kernel zeroed 3.6 to 4.4 huge pages per page kept), and filling them before
  extraction still left a whole-dataset query 30-70% slower than ordinary
  pages; filling ahead, by as many threads each taking whole pages, is kept
  for `"on"` and for kernels set to `enabled=always`.
- The memory of output arrays of up to 32 MiB is kept when they are freed,
  up to 128 MiB in all, and reused by the next query, as malloc's heap did
  for numpy's arrays: repeated queries of a few to tens of MiB no longer
  fault in their output memory every time. `opentimspy_cpp.release_kept_memory()`
  returns it to the system.

### R

- A `raw_intensity` column: intensities as stored, without the correction to
  a 100 ms accumulation time that `intensity` has. Given only when named in
  `columns` (it is not among the default columns), by `query`, `query_slice`,
  `rt_query` and `get_separate_frames`. As `intensity`, it is stored in R's
  32-bit integers.
- Indexing an `OpenTIMS` object (`D[frames]`) converts the frames to doubles
  on the worker threads, frame by frame: 1.4x faster on one thread, 2-3x on
  several.

## 1.2.3 (2026-11-03)

### Core

- The shared C++ library installs `NOTICE` (licences of the bundled SQLite,
  Zstandard and mio) next to its licence.

### Python

- Package metadata gives the licence as the SPDX expression `MIT` (PEP 639)
  instead of the full licence text; `LICENCE` and the new `NOTICE` (licences
  of the bundled SQLite, Zstandard and mio) ship in the wheel. Building from
  source needs scikit-build-core 0.11 or newer.

### R

- `OpenTIMS()` on a folder without `analysis.tdf` stops with "No analysis.tdf
  in <folder>" before opening a database connection, instead of RSQLite's
  "Could not connect to database" (which also leaked memory; CRAN's valgrind
  check would report it).

## 1.2.2 (2026-10-25)

### Core

- Extraction decodes frames in parallel, and decodes a frame requested several
  times only once.
- Optional lookup tables for Bruker's m/z and 1/K0 conversion, much faster
  when converting many peaks; calls into Bruker's library are serialised.
- Compressed frame headers are read without unaligned loads (undefined
  behaviour reported by CRAN's sanitizer checks).
- Errors from parallel decoding keep their message when R loads both libc++
  and libstdc++ (CRAN's fedora-clang check reported "c++ exception (unknown
  reason)").
- Repeated frames are extracted correctly in every column, and zstd flag
  overrides are honoured.
- The public header no longer includes SQLite, so consumers of the shared
  library need no SQLite headers.

### Python

- `get_separate_frames()` decodes each frame once.
- `query()` and `frame_arrays()` reject fractional, negative and out-of-range
  frame ids instead of truncating them.
- SQLite connections are closed, `framesTIC` is cached per instance, and
  invalid input raises exceptions instead of failing asserts.
- Docstrings of the conversion and retention-time functions describe what the
  code does.
- Requires Python 3.9 or later; pybind11 is no longer a runtime dependency.

### R

- Back on CRAN: the README installs it with `install.packages("opentimsr")`.
- New `get_separate_frames()`.
- Frames are decoded straight into R vectors.
- `download_bruker_proprietary_code()` reuses a library already downloaded
  (new argument `overwrite`) and never rewrites one in place: downloading it a
  second time in a session no longer crashes R (#21).
- Addressed CRAN's review of 2026-10-06: Title and Description wording, the
  `length()`, `range()` and `[` methods are exported, and examples that
  download Bruker's library use `\donttest{}` and write to `tempdir()`.

## 1.2.1 (2026-10-03)

### Core

- Frame extraction is thread-safe; cached frames no longer alias one buffer,
  and failed extraction joins its workers and restores the threading state.
- Frame ids are no longer assumed to run 1..N.
- Hardened against corrupted data: decompressed sizes are checked before
  allocation, unexpected dataset contents raise exceptions instead of failing
  asserts, and slice counters cannot wrap.
- Locale-independent number parsing, without side effects on the global
  locale.
- Frame counts are parsed as 64-bit on Windows; dlopen'ed SQLite symbols are
  resolved thread-safely; an SQLite busy timeout lets concurrent readers open
  the same dataset.
- Corrected intensities are clamped into the uint32 range.
- Conversion failures raise exceptions with Bruker's diagnostics.
- A C++ test suite, run in CI with sanitizers, Valgrind and fuzzing.

### Python

- Frame owners are kept alive while frame references exist.
- `query()` with `_sanitize=False` fills user-provided arrays.

### R

- Links the system zstd and no longer bundles zstd or SQLite; SQLite access
  goes through RSQLite.
- Mateusz Łącki is the maintainer.
- Frame numbers and slices are validated with clear errors; `range()` with
  `by = 0` no longer loops forever.
- `OpenTIMS()` expands `~` and relative paths, and opens `analysis.tdf`
  read-only.
- `download_bruker_proprietary_code()` stops clearly on platforms without
  Bruker's library.
- Released on GitHub as a source tarball and a Windows binary.

## 1.2.0 (2026-04-22)

- Built-in open-source m/z and 1/K0 converters, selectable per dataset, as an
  alternative to Bruker's library.
- Reworked build system: static and shared C++ libraries with CMake and
  pkg-config files; SQLite loaded from Python's own module or linked.
- Reworked R bindings with tests.
- Datasets whose frame ids do not start at 1 are supported.
- Asserts replaced by exceptions.

Earlier releases are described only by the git history.
