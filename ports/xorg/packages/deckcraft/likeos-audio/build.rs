//! Tells the linker where the libraries of LikeOS are.
//!
//! Copyright (C) 2026 The LikeOS Project

fn main() {
    println!("cargo::rerun-if-changed=build.rs");
    println!("cargo::rerun-if-env-changed=LIKEOS_SYSROOT");
    if let Ok(root) = std::env::var("LIKEOS_SYSROOT") {
        println!("cargo::rustc-link-search=native={root}/usr/lib");
    }
}
