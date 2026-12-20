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

    // Runtime SIMD dispatch for the frame decoder, as CMake's
    // opentims_add_simd_levels() sets it up (see opentims++/simd_kernels.h): on
    // x86 with GCC or Clang, the decode kernels are compiled once per level, each
    // in its own translation unit with that level's flags, and chosen at run time. Elsewhere
    // only the baseline kernels in the unity build exist. Every level must give
    // the same bits, so nothing is fused into multiply-adds; here that covers the
    // whole unity build, which includes simd_dispatch.cpp.
    let target_arch = std::env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    let compiler = build.get_compiler();
    let gnu_like = compiler.is_like_gnu() || compiler.is_like_clang();
    if gnu_like {
        build.flag("-ffp-contract=off");
    }
    if gnu_like && matches!(target_arch.as_str(), "x86_64" | "x86") {
        build.define("OPENTIMS_SIMD_DISPATCH", None);
        let levels: [(&str, &[&str]); 3] = [
            ("v2", &["-msse4.2", "-mpopcnt"]),
            ("v3", &["-mavx2", "-mfma"]),
            (
                "v4",
                &["-mavx512f", "-mavx512bw", "-mavx512dq", "-mavx512vl"],
            ),
        ];
        for (level, flags) in levels {
            let mut kernels = cc::Build::new();
            kernels
                .cpp(true)
                .std("c++20")
                .file(core.join(format!("simd_kernels_{level}.cpp")))
                .include(&core)
                .flag("-ffp-contract=off")
                .warnings(false);
            for flag in flags {
                kernels.flag(flag);
            }
            // Objects in the core library, not libraries of their own, so that the
            // link order cannot drop them.
            for object in kernels.compile_intermediates() {
                build.object(object);
            }
        }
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
