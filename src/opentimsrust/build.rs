// OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
// Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
//
// Licensed under the MIT License. See LICENCE file in the project root for details.

use std::path::PathBuf;

fn main() {
    let manifest = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    let core = manifest.join("opentims++");
    let shim = manifest.join("csrc").join("opentims_capi.cpp");
    let unity = core.join("opentims_all.cpp");

    let mut build = cc::Build::new();
    build
        .cpp(true)
        .std("c++20")
        .file(&unity)
        .file(&shim)
        .include(&core)
        // `#include <sqlite3.h>` resolves to the bundled header; the library itself
        // comes from libsqlite3-sys. Only long-stable SQLite functions are used.
        .include(core.join("sqlite"))
        .define("OPENTIMS_LINK_SQLITE_STATICALLY", None)
        .warnings(false);

    let target_env = std::env::var("CARGO_CFG_TARGET_ENV").unwrap_or_default();
    if target_env == "msvc" {
        build.flag("/EHsc").flag("/utf-8").define("NOMINMAX", None);
    }
    build.compile("opentims_core");

    let target_os = std::env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    // so_manager.cpp dlopen()s Bruker's library; glibc older than 2.34 keeps dlopen in libdl.
    if target_os == "linux" && target_env == "gnu" {
        println!("cargo:rustc-link-lib=dl");
    }

    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-changed={}", shim.display());
    for entry in std::fs::read_dir(&core).unwrap() {
        let path = entry.unwrap().path();
        if matches!(
            path.extension().and_then(|e| e.to_str()),
            Some("h" | "hpp" | "cpp")
        ) {
            println!("cargo:rerun-if-changed={}", path.display());
        }
    }
}
