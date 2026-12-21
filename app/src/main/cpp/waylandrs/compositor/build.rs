// Builds our own static copy of adrenotools (BSD-2-Clause, Billy Laws) for the Android target: the
// compositor loads its Vulkan driver through adrenotools_open_libvulkan exactly like the Classic library.
// The symbols stay local to this cdylib (Rust exports only #[no_mangle] items), so they never clash with
// the copy inside the Classic libbannerwayland.so that is loaded in the same process.
fn main() {
    let target = std::env::var("TARGET").unwrap_or_default();
    if !target.contains("android") {
        return;
    }
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../adrenotools");
    println!("cargo:rerun-if-changed=build.rs");
    for f in ["src/driver.cpp", "lib/linkernsbypass/android_linker_ns.cpp", "lib/linkernsbypass/elf_soname_patcher.cpp"] {
        println!("cargo:rerun-if-changed={}", root.join(f).display());
    }
    cc::Build::new()
        .cpp(true)
        .cpp_link_stdlib("c++_static")
        .std("c++17")
        .include(root.join("include"))
        .include(root.join("src"))
        .include(&root)
        .include(root.join("lib/linkernsbypass"))
        .file(root.join("src/driver.cpp"))
        .file(root.join("lib/linkernsbypass/android_linker_ns.cpp"))
        .file(root.join("lib/linkernsbypass/elf_soname_patcher.cpp"))
        .flag("-fvisibility=hidden")
        .flag("-Wno-unused-parameter")
        .flag("-Wno-missing-field-initializers")
        .flag("-Wno-format-truncation")
        .flag("-Wno-unused-command-line-argument")
        .compile("bwl_adrenotools");
    // Only the two C++ runtime archives are taken from the NDK's unversioned lib dir: that dir also holds
    // libc.a, which must never be found before the versioned libc.so (a static libc breaks dlopen/malloc).
    let out = std::path::PathBuf::from(std::env::var("OUT_DIR").unwrap_or_default());
    let mut dirs = vec![std::path::PathBuf::from("/root/tools/ndk-dl/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android")];
    for var in ["ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "ANDROID_NDK_LATEST_HOME"] {
        if let Ok(ndk) = std::env::var(var) {
            dirs.insert(0, std::path::PathBuf::from(format!("{ndk}/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android")));
        }
    }
    for lib in ["libc++abi.a", "libc++_static.a"] {
        if let Some(src) = dirs.iter().map(|d| d.join(lib)).find(|p| p.exists()) {
            let _ = std::fs::copy(&src, out.join(lib));
        }
    }
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=c++abi");
    println!("cargo:rustc-link-lib=dylib=c");
    println!("cargo:rustc-link-lib=dylib=android");
    println!("cargo:rustc-link-lib=dylib=nativewindow");
    println!("cargo:rustc-link-lib=dylib=log");
    println!("cargo:rustc-link-lib=dylib=dl");
}
