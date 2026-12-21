// SPDX-License-Identifier: GPL-3.0-or-later
//! Build script for bwl_framegen.
//!
//! 1. Win-FG's committed SPIR-V (`../../winlator/winfg/embedded_shaders.hpp`, the same header the
//!    Classic compositor and the X11 renderer compile in) is decoded word for word into
//!    `$OUT_DIR/winfg_<name>.spv`, which `src/winfg/shaders.rs` embeds with `include_bytes!`.
//!    No shader is recompiled: the bytes are the committed ones, and the word count of every
//!    array is checked against the header's own `<NAME>_LEN`.
//! 2. On Android only: WinNative's WFG (`vkr_dis.c`, MIT, vendored unmodified) and our
//!    `csrc/wfg_glue.c` are compiled into a static library (hidden visibility, like the Classic
//!    CMake `wfg` target).
//! 3. A provenance hash of the Rust Win-FG port plus its shader header (the Rust counterpart of
//!    Classic's WINFG_CHAIN_HASH) for the "engine ready" log line.

use std::env;
use std::error::Error;
use std::fs;
use std::path::{Path, PathBuf};

/// Win-FG shaders in `embedded::Shader` order (the header's enum).
const WINFG_SHADERS: [&str; 10] = [
    "OF3_LUMA",
    "OF3_DOWNSAMPLE",
    "OF3_FLOW",
    "OF3_EXPAND",
    "OF3_FLOW_M4",
    "OF3_EXPAND_M4",
    "OF3_GM_REDUCE",
    "OF3_GM_PREWARP",
    "OF3_FLOWREG",
    "WFG_SYNTH",
];

fn main() -> Result<(), Box<dyn Error>> {
    let manifest = PathBuf::from(env::var("CARGO_MANIFEST_DIR")?);
    let out = PathBuf::from(env::var("OUT_DIR")?);
    let winlator = manifest.join("../../winlator");

    embed_winfg_shaders(&winlator.join("winfg/embedded_shaders.hpp"), &out)?;
    write_provenance(&manifest, &winlator, &out)?;

    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("android") {
        build_wfg(&manifest, &winlator)?;
    }
    println!("cargo:rerun-if-changed=build.rs");
    Ok(())
}

/// Decode `static const uint32_t <NAME>_SPV[] = {0x..u,...};` and check `<NAME>_LEN = n;`.
fn parse_array(text: &str, name: &str) -> Result<Vec<u32>, Box<dyn Error>> {
    let open = format!("static const uint32_t {name}_SPV[] = {{");
    let start = text.find(&open).ok_or_else(|| format!("{name}_SPV not found in embedded_shaders.hpp"))?;
    let body_start = start + open.len();
    let body_len = text[body_start..].find("};").ok_or_else(|| format!("{name}_SPV is not terminated"))?;
    let mut words = Vec::new();
    for tok in text[body_start..body_start + body_len].split(',') {
        let t = tok.trim();
        if t.is_empty() {
            continue;
        }
        let hex = t
            .strip_prefix("0x")
            .and_then(|h| h.strip_suffix('u').or(Some(h)))
            .ok_or_else(|| format!("{name}_SPV: unexpected token {t:?}"))?;
        words.push(u32::from_str_radix(hex, 16)?);
    }
    let len_key = format!("{name}_LEN = ");
    let lpos = text.find(&len_key).ok_or_else(|| format!("{name}_LEN not found"))?;
    let lrest = &text[lpos + len_key.len()..];
    let lend = lrest.find(';').ok_or_else(|| format!("{name}_LEN is not terminated"))?;
    let len: usize = lrest[..lend].trim().parse()?;
    if len != words.len() {
        return Err(format!("{name}: {} words decoded but {name}_LEN = {len}", words.len()).into());
    }
    if words.first() != Some(&0x0723_0203) {
        return Err(format!("{name}: not SPIR-V (magic {:?})", words.first()).into());
    }
    Ok(words)
}

fn embed_winfg_shaders(header: &Path, out: &Path) -> Result<(), Box<dyn Error>> {
    println!("cargo:rerun-if-changed={}", header.display());
    let text = fs::read_to_string(header)?;
    for name in WINFG_SHADERS {
        let words = parse_array(&text, name)?;
        let mut bytes = Vec::with_capacity(words.len() * 4);
        for w in &words {
            bytes.extend_from_slice(&w.to_le_bytes());
        }
        fs::write(out.join(format!("winfg_{}.spv", name.to_ascii_lowercase())), bytes)?;
    }
    Ok(())
}

/// FNV-1a 64 over the Rust Win-FG port and the shader header: a provenance stamp that changes
/// with any edit, like Classic's WINFG_CHAIN_HASH (which hashes the C++ chain files).
fn write_provenance(manifest: &Path, winlator: &Path, out: &Path) -> Result<(), Box<dyn Error>> {
    let files = [
        manifest.join("src/winfg/mod.rs"),
        manifest.join("src/winfg/framegen.rs"),
        manifest.join("src/winfg/config.rs"),
        manifest.join("src/winfg/shaders.rs"),
        winlator.join("winfg/embedded_shaders.hpp"),
    ];
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    for f in &files {
        println!("cargo:rerun-if-changed={}", f.display());
        // A missing file (first build of a partial checkout) only changes the stamp.
        let data = fs::read(f).unwrap_or_default();
        for b in data {
            h ^= u64::from(b);
            h = h.wrapping_mul(0x0000_0100_0000_01b3);
        }
    }
    fs::write(out.join("winfg_chain_hash.txt"), format!("{:012x}", h & 0xffff_ffff_ffff))?;
    Ok(())
}

fn build_wfg(manifest: &Path, winlator: &Path) -> Result<(), Box<dyn Error>> {
    let wfg = winlator.join("wfg");
    for f in ["vkr_dis.c", "vkr_dis.h", "vk_dispatch.h"] {
        println!("cargo:rerun-if-changed={}", wfg.join(f).display());
    }
    let glue = manifest.join("csrc/wfg_glue.c");
    println!("cargo:rerun-if-changed={}", glue.display());
    cc::Build::new()
        .file(wfg.join("vkr_dis.c"))
        .file(&glue)
        .include(&wfg)
        .include(wfg.join("gen"))
        .flag("-fvisibility=hidden")
        // Third-party code compiled as is: its diagnostics are not ours to fix here.
        .flag("-w")
        .warnings(false)
        .compile("bwl_wfg");
    println!("cargo:rustc-link-lib=log");
    Ok(())
}
