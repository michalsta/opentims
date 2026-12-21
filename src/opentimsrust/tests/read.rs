// OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
// Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
//
// Licensed under the MIT License. See LICENCE file in the project root for details.

//! Tests against pytest/test.d, the tiny synthetic dataset the Python and R suites use.

use std::ops::ControlFlow;
use std::path::PathBuf;

use opentimsrust::{Columns, Conversion, Error, OpenOptions, OpenTims, PeakBuffers, Workspace};

fn data_path() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("tests")
        .join("test.d")
}

fn open() -> OpenTims {
    OpenOptions::new()
        .conversion(Conversion::OpenSource)
        .open(data_path())
        .unwrap()
}

// From pytest/test_opensource.py: frame, scan, tof, intensity, mz, inv_ion_mobility, retention_time.
const EXPECTED: [(u32, u32, u32, u32, f64, f64, f64); 10] = [
    (
        1,
        33,
        268877,
        10,
        796.9985194813775,
        1.5640522875816993,
        0.644238,
    ),
    (
        1,
        49,
        36849,
        10,
        99.42108214671732,
        1.5466230936819172,
        0.644238,
    ),
    (
        1,
        53,
        356994,
        87,
        1236.633340924859,
        1.5422657952069718,
        0.644238,
    ),
    (
        1,
        59,
        366925,
        10,
        1292.2118408784838,
        1.5357298474945535,
        0.644238,
    ),
    (
        1,
        62,
        103614,
        80,
        231.8093673885497,
        1.5324618736383444,
        0.644238,
    ),
    (
        2,
        54,
        399169,
        10,
        1481.0866010361667,
        1.5411764705882354,
        0.751175,
    ),
    (
        2,
        56,
        205746,
        51,
        541.1613947631356,
        1.5389978213507627,
        0.751175,
    ),
    (
        2,
        73,
        205657,
        10,
        540.8355715906617,
        1.520479302832244,
        0.751175,
    ),
    (
        2,
        80,
        66533,
        10,
        151.46433815861303,
        1.5128540305010894,
        0.751175,
    ),
    (
        2,
        83,
        315625,
        10,
        1018.2569352019063,
        1.5095860566448802,
        0.751175,
    ),
];

fn close(a: f64, b: f64) -> bool {
    (a - b).abs() <= 1e-6 + 1e-5 * b.abs()
}

#[test]
fn metadata() {
    let ot = open();
    assert_eq!(ot.min_frame_id(), 1);
    assert_eq!(ot.max_frame_id(), 2);
    assert_eq!(ot.num_frames(), 2);
    assert!(ot.has_frame(1) && ot.has_frame(2) && !ot.has_frame(3));
    assert_eq!(ot.num_peaks_total(), 10);
    assert_eq!(ot.max_peaks_in_frame(), 5);
    let frames = ot.frames();
    assert_eq!(frames.iter().map(|f| f.id).collect::<Vec<_>>(), vec![1, 2]);
    assert!(frames.iter().all(|f| f.num_peaks == 5));
    assert!(close(frames[0].time, 0.644238) && close(frames[1].time, 0.751175));
    assert_eq!(ot.frame(2), Some(frames[1]));
    assert_eq!(ot.frame(7), None);
    assert_eq!(ot.path(), data_path());
}

#[test]
fn query_all_columns_matches_opentimspy() {
    let ot = open();
    let p = ot.query(&[1, 2], Columns::ALL).unwrap();
    assert_eq!(p.len(), EXPECTED.len());
    for (i, e) in EXPECTED.iter().enumerate() {
        assert_eq!(
            (p.frame[i], p.scan[i], p.tof[i], p.intensity[i]),
            (e.0, e.1, e.2, e.3),
            "row {i}"
        );
        assert!(close(p.mz[i], e.4), "mz row {i}: {} vs {}", p.mz[i], e.4);
        assert!(close(p.inv_ion_mobility[i], e.5), "1/K0 row {i}");
        assert!(close(p.retention_time[i], e.6), "rt row {i}");
    }
    assert_eq!(ot.query_all(Columns::ALL).unwrap(), p);
    assert_eq!(ot.query_slice(1, 3, 1, Columns::ALL).unwrap(), p);
}

#[test]
fn default_conversion_is_opensource() {
    let ot = OpenTims::open(data_path()).unwrap();
    let p = ot.query(&[1], Columns::MZ).unwrap();
    assert!(close(p.mz[0], EXPECTED[0].4));
}

#[test]
fn column_subsets_and_order() {
    let ot = open();
    let p = ot
        .query(&[2, 1, 2], Columns::FRAME | Columns::INTENSITY)
        .unwrap();
    assert_eq!(p.len(), 15);
    assert!(p.scan.is_empty() && p.mz.is_empty() && p.retention_time.is_empty());
    assert_eq!(&p.frame[..5], &[2; 5]);
    assert_eq!(&p.frame[5..10], &[1; 5]);
    assert_eq!(&p.intensity[..5], &[10, 51, 10, 10, 10]);
    let none = ot.query(&[1], Columns::NONE).unwrap();
    assert_eq!(none.len(), 5);
    assert!(none.frame.is_empty());
    let empty = ot.query(&[], Columns::ALL).unwrap();
    assert!(empty.is_empty() && empty.frame.is_empty());
    assert_eq!(ot.query_slice(2, 3, 5, Columns::RAW).unwrap().len(), 5);
    assert!(matches!(
        ot.query_slice(1, 3, 0, Columns::RAW),
        Err(Error::InvalidArgument(_))
    ));
}

#[test]
fn missing_frame_is_an_error() {
    let ot = open();
    assert!(matches!(
        ot.query(&[1, 3], Columns::ALL),
        Err(Error::OpenTims(_))
    ));
    assert!(ot.num_peaks_in_frames(&[42]).is_err());
    assert!(ot.for_each_peak(42, |_, _, _| {}).is_err());
    assert!(ot.tof_to_mz(42, &[1]).is_err());
}

#[test]
fn open_errors() {
    let err = OpenTims::open("/nonexistent/path.d").unwrap_err();
    assert!(matches!(err, Error::OpenTims(_)));
    assert!(!err.to_string().is_empty());
    let err = OpenOptions::new()
        .conversion(Conversion::Bruker)
        .open(data_path())
        .unwrap_err();
    assert!(err.to_string().contains("setup_bruker"), "{err}");
}

#[test]
fn no_conversion() {
    let ot = OpenOptions::new()
        .conversion(Conversion::None)
        .open(data_path())
        .unwrap();
    assert!(ot.query(&[1], Columns::RAW).is_ok());
    assert!(ot.query(&[1], Columns::MZ).is_err());
}

#[test]
fn extract_into_buffers() {
    let ot = open();
    let mut tof = vec![0u32; 12];
    let mut mz = vec![0f64; 10];
    let n = ot
        .extract_into(
            &[1, 2],
            PeakBuffers {
                tof: Some(&mut tof),
                mz: Some(&mut mz),
                ..Default::default()
            },
        )
        .unwrap();
    assert_eq!(n, 10);
    for (i, e) in EXPECTED.iter().enumerate() {
        assert_eq!(tof[i], e.2);
        assert!(close(mz[i], e.4));
    }
    assert_eq!(&tof[10..], &[0, 0]);
    let mut small = vec![0u32; 9];
    let err = ot.extract_into(
        &[1, 2],
        PeakBuffers {
            scan: Some(&mut small),
            ..Default::default()
        },
    );
    assert!(matches!(err, Err(Error::InvalidArgument(_))));
}

#[test]
fn tic() {
    let ot = open();
    assert_eq!(
        ot.frames_tic().unwrap(),
        vec![10 + 10 + 87 + 10 + 80, 10 + 51 + 10 + 10 + 10]
    );
}

#[test]
fn converters_round_trip() {
    let ot = open();
    let tofs: Vec<u32> = EXPECTED.iter().map(|e| e.2).collect();
    let mzs = ot.tof_to_mz(1, &tofs).unwrap();
    for (m, e) in mzs.iter().zip(EXPECTED.iter()) {
        assert!(close(*m, e.4));
    }
    let back = ot.mz_to_tof(1, &mzs).unwrap();
    for (b, t) in back.iter().zip(tofs.iter()) {
        assert!(b.abs_diff(*t) <= 1, "{b} vs {t}");
    }
    let scans: Vec<u32> = EXPECTED.iter().map(|e| e.1).collect();
    let ims = ot.scan_to_inv_mobility(1, &scans).unwrap();
    for (im, e) in ims.iter().zip(EXPECTED.iter()) {
        assert!(close(*im, e.5));
    }
    let back = ot.inv_mobility_to_scan(1, &ims).unwrap();
    for (b, s) in back.iter().zip(scans.iter()) {
        assert!(b.abs_diff(*s) <= 1, "{b} vs {s}");
    }
    assert!(ot.tof_to_mz(1, &[]).unwrap().is_empty());
}

#[test]
fn lookup_tables_need_bruker() {
    let mut ot = open();
    assert!(ot.set_mz_lookup_frame(Some(1)).is_err());
    assert!(ot.set_inv_ion_mobility_lookup_frame(None).is_err());
}

#[test]
fn peak_visitor() {
    let ot = open();
    let mut seen = Vec::new();
    ot.for_each_peak(2, |s, t, i| seen.push((s, t, i))).unwrap();
    let want: Vec<_> = EXPECTED[5..].iter().map(|e| (e.1, e.2, e.3)).collect();
    assert_eq!(seen, want);

    let mut count = 0;
    let found = ot
        .try_for_each_peak(1, |scan, _, intensity| {
            count += 1;
            if intensity > 50 {
                ControlFlow::Break(scan)
            } else {
                ControlFlow::Continue(())
            }
        })
        .unwrap();
    assert_eq!((found, count), (Some(53), 3));
    assert_eq!(
        ot.try_for_each_peak(1, |_, _, _| ControlFlow::<()>::Continue(()))
            .unwrap(),
        None
    );
}

#[test]
fn peak_visitor_panic_propagates() {
    let ot = open();
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        ot.for_each_peak(1, |_, _, _| panic!("boom")).unwrap();
    }));
    let payload = r.unwrap_err();
    assert_eq!(payload.downcast_ref::<&str>(), Some(&"boom"));
    // The handle is still usable.
    assert_eq!(ot.query(&[1], Columns::RAW).unwrap().len(), 5);
}

fn reference_sums(
    ot: &OpenTims,
    frames: &[u32],
    start: &[i64],
    stop: &[i64],
    n_scans: usize,
    min_i: u64,
) -> Vec<[u64; 2]> {
    let n_regions = start.len() / n_scans;
    let mut out = Vec::new();
    for &f in frames {
        let p = ot
            .query(&[f], Columns::SCAN | Columns::TOF | Columns::INTENSITY)
            .unwrap();
        for r in 0..n_regions {
            let mut s = [0u64; 2];
            for i in 0..p.len() {
                let k = r * n_scans + p.scan[i] as usize;
                let tof = p.tof[i] as i64;
                if tof >= start[k] && tof < stop[k] {
                    s[1] += p.intensity[i] as u64;
                    if p.intensity[i] as u64 >= min_i {
                        s[0] += p.intensity[i] as u64;
                    }
                }
            }
            out.push(s);
        }
    }
    out
}

#[test]
fn tof_range_sums() {
    let ot = open();
    let n_scans = ot
        .frames()
        .iter()
        .map(|f| f.num_scans as usize)
        .max()
        .unwrap();
    // Region 0: everything; region 1: a TOF window; region 2: empty (start >= stop).
    let mut start = vec![i64::MIN; n_scans];
    let mut stop = vec![i64::MAX; n_scans];
    start.extend(std::iter::repeat(100_000).take(n_scans));
    stop.extend(std::iter::repeat(300_000).take(n_scans));
    start.extend(std::iter::repeat(5).take(n_scans));
    stop.extend(std::iter::repeat(5).take(n_scans));
    let frames = [1, 2, 1];
    for min_i in [0, 11, 1 << 40] {
        for threads in [1, 4] {
            opentimsrust::set_num_threads(threads).unwrap();
            let got = ot
                .sum_intensity_in_tof_ranges(&frames, &start, &stop, n_scans, min_i)
                .unwrap();
            assert_eq!(got.len(), 9);
            assert_eq!(
                got,
                reference_sums(&ot, &frames, &start, &stop, n_scans, min_i)
            );
        }
    }
    opentimsrust::set_num_threads(0).unwrap();
    let got = ot
        .sum_intensity_in_tof_ranges(&frames, &start, &stop, n_scans, 0)
        .unwrap();
    assert_eq!(got[0], [197, 197]);
    assert!(ot
        .sum_intensity_in_tof_ranges(&frames, &start[..5], &stop[..5], 3, 0)
        .is_err());
    assert!(ot
        .sum_intensity_in_tof_ranges(&frames, &start[..2], &stop[..2], 1, 0)
        .is_err()); // too few scans
}

#[test]
fn handles_move_between_threads() {
    let handles: Vec<_> = (0..4)
        .map(|_| {
            let ot = open();
            std::thread::spawn(move || ot.query_all(Columns::ALL).unwrap())
        })
        .collect();
    let want = open().query_all(Columns::ALL).unwrap();
    for h in handles {
        assert_eq!(h.join().unwrap(), want);
    }
}

// Extracts `ids` with a workspace, into columns sized for them.
fn extract_with(ot: &OpenTims, ws: &mut Workspace, ids: &[u32]) -> opentimsrust::Peaks {
    let want = ot
        .query(ids, Columns::ALL | Columns::RAW_INTENSITY)
        .unwrap();
    let n = want.len();
    let (mut frame, mut scan, mut tof, mut intensity, mut raw) =
        (vec![0; n], vec![0; n], vec![0; n], vec![0; n], vec![0; n]);
    let (mut mz, mut im, mut rt) = (vec![0.0; n], vec![0.0; n], vec![0.0; n]);
    let got = ot
        .extract_into_with(
            ws,
            ids,
            PeakBuffers {
                frame: Some(&mut frame),
                scan: Some(&mut scan),
                tof: Some(&mut tof),
                intensity: Some(&mut intensity),
                mz: Some(&mut mz),
                inv_ion_mobility: Some(&mut im),
                retention_time: Some(&mut rt),
                raw_intensity: Some(&mut raw),
            },
        )
        .unwrap();
    assert_eq!(got, n);
    assert_eq!(frame, want.frame);
    assert_eq!(scan, want.scan);
    assert_eq!(tof, want.tof);
    assert_eq!(intensity, want.intensity);
    assert_eq!(mz, want.mz);
    assert_eq!(im, want.inv_ion_mobility);
    assert_eq!(rt, want.retention_time);
    assert_eq!(raw, want.raw_intensity);
    want
}

#[test]
fn workspace_extraction_matches_query() {
    let ot = open();
    let mut ws = Workspace::new().unwrap();
    for ids in [&[1u32, 2][..], &[2, 1, 2], &[2], &[]] {
        extract_with(&ot, &mut ws, ids);
    }
    // Column subsets, and a buffer larger than needed.
    let mut tof = vec![7u32; 12];
    let n = ot
        .extract_into_with(
            &mut ws,
            &[1, 2],
            PeakBuffers {
                tof: Some(&mut tof),
                ..Default::default()
            },
        )
        .unwrap();
    assert_eq!(n, 10);
    let want: Vec<u32> = EXPECTED.iter().map(|e| e.2).collect();
    assert_eq!(&tof[..10], &want[..]);
    assert_eq!(&tof[10..], &[7, 7]);

    let mut small = vec![0u32; 9];
    let err = ot.extract_into_with(
        &mut ws,
        &[1, 2],
        PeakBuffers {
            scan: Some(&mut small),
            ..Default::default()
        },
    );
    assert!(matches!(err, Err(Error::InvalidArgument(_))));
    let mut buf = vec![0u32; 10];
    let err = ot.extract_into_with(
        &mut ws,
        &[1, 3],
        PeakBuffers {
            tof: Some(&mut buf),
            ..Default::default()
        },
    );
    assert!(matches!(err, Err(Error::OpenTims(_))));
    // The workspace is still usable after an error.
    extract_with(&ot, &mut ws, &[2, 1]);
}

#[test]
fn workspace_peak_visitor() {
    let ot = open();
    let mut ws = Workspace::new().unwrap();
    for id in [1, 2, 1] {
        let (mut a, mut b) = (Vec::new(), Vec::new());
        ot.for_each_peak(id, |s, t, i| a.push((s, t, i))).unwrap();
        ot.for_each_peak_with(&mut ws, id, |s, t, i| b.push((s, t, i)))
            .unwrap();
        assert_eq!(a, b);
    }
    let found = ot
        .try_for_each_peak_with(&mut ws, 1, |scan, _, intensity| {
            if intensity > 50 {
                ControlFlow::Break(scan)
            } else {
                ControlFlow::Continue(())
            }
        })
        .unwrap();
    assert_eq!(found, Some(53));
    assert!(ot.for_each_peak_with(&mut ws, 3, |_, _, _| ()).is_err());
}

#[test]
fn one_handle_shared_by_threads() {
    fn sync<T: Sync + Send>() {}
    sync::<OpenTims>();

    let ot = open();
    let every = Columns::ALL | Columns::RAW_INTENSITY;
    let want = ot.query_all(every).unwrap();
    let want_tic = ot.frames_tic().unwrap();
    // One extraction thread sends every query down the core's single-threaded path,
    // whose scratch the threads then contend for.
    for threads in [1, 0] {
        opentimsrust::set_num_threads(threads).unwrap();
        std::thread::scope(|s| {
            for _ in 0..8 {
                s.spawn(|| {
                    let mut ws = Workspace::new().unwrap();
                    for _ in 0..50 {
                        assert_eq!(ot.query_all(every).unwrap(), want);
                        assert_eq!(ot.query(&[2], Columns::ALL).unwrap().tof, want.tof[5..]);
                        assert_eq!(extract_with(&ot, &mut ws, &[1, 2]), want);
                        assert_eq!(ot.frames_tic().unwrap(), want_tic);
                        let mut n = 0;
                        ot.for_each_peak_with(&mut ws, 1, |_, _, _| n += 1).unwrap();
                        assert_eq!(n, 5);
                    }
                });
            }
        });
    }
    opentimsrust::set_num_threads(0).unwrap();
}

/// A copy of test.d with AccumulationTime 40 ms in frame 1 and 137.5 ms in frame 2,
/// so that corrected and raw intensities differ.
fn varied_accumulation_times() -> PathBuf {
    let dir = std::env::temp_dir().join(format!("opentimsrust-raw-{}", std::process::id()));
    let target = dir.join("varied.d");
    std::fs::create_dir_all(&target).unwrap();
    for name in ["analysis.tdf", "analysis.tdf_bin"] {
        std::fs::copy(data_path().join(name), target.join(name)).unwrap();
    }
    let tdf = std::ffi::CString::new(target.join("analysis.tdf").to_str().unwrap()).unwrap();
    let sql = std::ffi::CString::new(
        "UPDATE Frames SET AccumulationTime = 40 WHERE Id = 1; \
         UPDATE Frames SET AccumulationTime = 137.5 WHERE Id = 2;",
    )
    .unwrap();
    unsafe {
        use libsqlite3_sys as sql3;
        let mut db = std::ptr::null_mut();
        assert_eq!(sql3::sqlite3_open(tdf.as_ptr(), &mut db), sql3::SQLITE_OK);
        let rc = sql3::sqlite3_exec(
            db,
            sql.as_ptr(),
            None,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
        );
        sql3::sqlite3_close(db);
        assert_eq!(rc, sql3::SQLITE_OK);
    }
    target
}

#[test]
fn raw_intensities() {
    assert!(!Columns::ALL.contains(Columns::RAW_INTENSITY));
    let ot = open();
    let p = ot
        .query(&[1, 2], Columns::INTENSITY | Columns::RAW_INTENSITY)
        .unwrap();
    assert_eq!(p.raw_intensity, p.intensity, "test.d has 100 ms frames");
    assert!(ot
        .query(&[1, 2], Columns::ALL)
        .unwrap()
        .raw_intensity
        .is_empty());

    let path = varied_accumulation_times();
    let ot = OpenOptions::new()
        .conversion(Conversion::OpenSource)
        .open(&path)
        .unwrap();
    for (frame, acc) in [(1u32, 40.0f64), (2, 137.5)] {
        let p = ot
            .query(&[frame], Columns::INTENSITY | Columns::RAW_INTENSITY)
            .unwrap();
        assert_ne!(p.raw_intensity, p.intensity);
        let corrected: Vec<u32> = p
            .raw_intensity
            .iter()
            .map(|&r| (r as f64 * (100.0 / acc) + 0.5).floor() as u32)
            .collect();
        assert_eq!(p.intensity, corrected, "frame {frame}");
    }

    let ids = [2, 1, 2];
    let expected = ot
        .query(&ids, Columns::ALL | Columns::RAW_INTENSITY)
        .unwrap();
    assert_eq!(
        ot.query(&ids, Columns::RAW_INTENSITY)
            .unwrap()
            .raw_intensity,
        expected.raw_intensity
    );
    let n = expected.len();
    let mut ws = Workspace::new().unwrap();
    for use_ws in [false, true] {
        let (mut raw, mut tof) = (vec![0u32; n], vec![0u32; n]);
        let out = PeakBuffers {
            tof: Some(&mut tof),
            raw_intensity: Some(&mut raw),
            ..Default::default()
        };
        let written = if use_ws {
            ot.extract_into_with(&mut ws, &ids, out).unwrap()
        } else {
            ot.extract_into(&ids, out).unwrap()
        };
        assert_eq!(written, n);
        assert_eq!(raw, expected.raw_intensity, "workspace: {use_ws}");
        assert_eq!(tof, expected.tof, "workspace: {use_ws}");
    }
    let mut short = vec![0u32; n - 1];
    let out = PeakBuffers {
        raw_intensity: Some(&mut short),
        ..Default::default()
    };
    assert!(matches!(
        ot.extract_into(&ids, out),
        Err(Error::InvalidArgument(_))
    ));
    drop(ot);
    let _ = std::fs::remove_dir_all(path.parent().unwrap());
}
