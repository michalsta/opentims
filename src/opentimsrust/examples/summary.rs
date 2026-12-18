// OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
// Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
//
// Licensed under the MIT License. See LICENCE file in the project root for details.

//! Prints a summary of a timsTOF dataset and its first peaks.
//!
//!     cargo run --release --example summary -- path/to/sample.d [path/to/libtimsdata.so]

use opentimsrust::{Columns, OpenTims};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut args = std::env::args().skip(1);
    let path = args
        .next()
        .ok_or("usage: summary <dataset.d> [bruker library]")?;
    if let Some(bruker) = args.next() {
        opentimsrust::setup_bruker(bruker)?;
    }

    let ot = OpenTims::open(&path)?;
    let frames = ot.frames();
    let ms1 = frames.iter().filter(|f| f.msms_type == 0).count();
    println!(
        "{path}: {} frames ({ms1} MS1), ids {}..={}",
        frames.len(),
        ot.min_frame_id(),
        ot.max_frame_id()
    );
    println!(
        "{} peaks, at most {} in a frame",
        ot.num_peaks_total(),
        ot.max_peaks_in_frame()
    );

    let tic = ot.frames_tic()?;
    if let Some((i, max)) = tic.iter().enumerate().max_by_key(|(_, t)| **t) {
        println!(
            "highest TIC: {max} in frame {}",
            ot.min_frame_id() as usize + i
        );
    }

    let first = ot.min_frame_id();
    let peaks = ot.query(&[first], Columns::ALL)?;
    println!("frame {first}: {} peaks", peaks.len());
    println!(
        "{:>6} {:>8} {:>10} {:>12} {:>8} {:>10}",
        "scan", "tof", "intensity", "m/z", "1/K0", "rt [s]"
    );
    for i in 0..peaks.len().min(10) {
        println!(
            "{:>6} {:>8} {:>10} {:>12.4} {:>8.4} {:>10.3}",
            peaks.scan[i],
            peaks.tof[i],
            peaks.intensity[i],
            peaks.mz[i],
            peaks.inv_ion_mobility[i],
            peaks.retention_time[i]
        );
    }
    Ok(())
}
