// Emits link directives only. The static library is produced by ../../build_rust.sh,
// which runs the C++ compiler; this keeps the crate dependency-free and offline.
use std::path::PathBuf;

fn main() {
    let manifest = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    let core = manifest.parent().unwrap().to_path_buf();
    println!("cargo:rustc-link-search=native={}", core.display());
    println!("cargo:rustc-link-lib=static=mlc");
    // C++ runtime needed by the linked object files.
    println!("cargo:rustc-link-lib=dylib=stdc++");
    println!("cargo:rerun-if-changed={}", core.join("libmlc.a").display());
}
