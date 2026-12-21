// Generates the dispatch stubs (src/dispatch.rs): one 32-byte AArch64 stub per slot that swaps the
// wrapped dispatchable handle in x0 for the driver's handle and tail-jumps to the driver function
// stored in the object's slot table. Signature-agnostic: only x0, x16 and x17 are touched.

use std::fmt::Write as _;

const SLOTS: usize = 1024;

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    let out = std::env::var("OUT_DIR").expect("OUT_DIR");
    let mut s = String::new();
    s.push_str(".text\n.p2align 12\n.globl bwl_vk_stubs\n.hidden bwl_vk_stubs\n.type bwl_vk_stubs,%function\nbwl_vk_stubs:\n");
    for i in 0..SLOTS {
        // hint #34 = bti c (a NOP on cores without BTI)
        let _ = write!(
            s,
            "  hint #34\n  mov x16, x0\n  ldr x0, [x16, #8]\n  ldr x17, [x16, #16]\n  ldr x17, [x17, #{}]\n  br x17\n  .p2align 5\n",
            i * 8
        );
    }
    let _ = writeln!(s, ".size bwl_vk_stubs, {}", SLOTS * 32);
    std::fs::write(format!("{out}/stubs.s"), s).expect("write stubs.s");
    println!("cargo:rustc-env=BWL_STUB_SLOTS={SLOTS}");

    // The ICD is loaded into a process that already has bionic: libc/libdl/libm must be the dynamic
    // ones. Naming the .so files verbatim puts them ahead of std's -lc, so a linker setup whose first
    // search directory holds only libc.a (the NDK's unversioned sysroot lib dir) still links them
    // dynamically.
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("android") {
        for lib in ["libc.so", "libdl.so", "libm.so"] {
            println!("cargo:rustc-link-lib=dylib:+verbatim={lib}");
        }
    }
}
