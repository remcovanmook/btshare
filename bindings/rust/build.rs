// SPDX-License-Identifier: BSD-2-Clause
// The C library is compiled into the crate: a Rust program needs no library installed.
// BTSHARE_SRC names the top of a btshare checkout; by default the one this crate is in.
use std::path::PathBuf;

fn main() {
    let top = std::env::var_os("BTSHARE_SRC")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../.."));
    let mut build = cc::Build::new();
    build.include(top.join("include")).flag("-std=gnu11").warnings(false);
    if let Some(helper) = std::env::var_os("BTSHARE_HELPER") {
        build.define("BTS_HELPER", format!("\"{}\"", helper.to_string_lossy()).as_str());
    }
    for f in ["claim", "mgmt", "addr", "keys", "join", "item", "advert", "scan", "channel", "pairing", "sdp", "gatt", "gattc", "helper"] {
        let path = top.join("src").join(format!("{f}.c"));
        println!("cargo:rerun-if-changed={}", path.display());
        build.file(path);
    }
    let errno = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("src/errno.c");
    println!("cargo:rerun-if-changed={}", errno.display());
    build.file(errno);
    println!("cargo:rerun-if-changed={}", top.join("include/btshare.h").display());
    println!("cargo:rerun-if-env-changed=BTSHARE_SRC");
    build.compile("btshare");
}
