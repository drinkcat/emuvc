//! On macOS the shim stands in for libusb-1.0.0.dylib (found first through DYLD_LIBRARY_PATH, see
//! docs/MACOS.md). dyld refuses a library whose compatibility version is lower than the one a
//! program was linked against (libusb's is a small number), and Rust leaves it at 0.0.0: claim a
//! high one.

fn main() {
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos") {
        println!("cargo:rustc-cdylib-link-arg=-Wl,-install_name,@rpath/libusb-1.0.0.dylib");
        println!("cargo:rustc-cdylib-link-arg=-Wl,-compatibility_version,100.0.0");
        println!("cargo:rustc-cdylib-link-arg=-Wl,-current_version,100.0.0");
    }
}
