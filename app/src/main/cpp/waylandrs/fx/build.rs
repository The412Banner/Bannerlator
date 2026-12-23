//! Extracts the SPIR-V `uint32_t` arrays (and the NIS coefficient floats) from the C headers Classic
//! compiles, so this crate embeds exactly the same bytes. No shader is compiled here.
//!
//! Header form (glslangValidator --vn): `const uint32_t <name>[] = { 0x07230203,0x00010000,... };`
//! nis_coef.h: `static const float kNisCoef<Bank>[64 * 8] = { 0.0000f, -0.0127f, ... };` (hand-written).

use std::env;
use std::fmt::Write as _;
use std::fs;
use std::path::{Path, PathBuf};

/// (Rust name, header file, C array name). `W` = app/src/main/cpp/winlator, `C` = waylandcomp/src.
const SPIRV: &[(&str, char, &str, &str)] = &[
    ("UPSCALE_VERT", 'W', "upscale_vert.h", "upscale_vert_code"),
    ("SGSR_FRAG", 'W', "sgsr_frag.h", "sgsr_code"),
    ("SGSR_QUALITY_FRAG", 'W', "sgsr_quality_frag.h", "sgsr_quality_code"),
    ("NIS_FRAG", 'W', "nis_frag.h", "nis_code"),
    ("FSR_EASU_FRAG", 'W', "fsr_easu_frag.h", "fsr_easu_code"),
    ("FSR_RCAS_FRAG", 'W', "fsr_rcas_frag.h", "fsr_rcas_code"),
    ("CAS_FRAG", 'W', "cas_frag.h", "cas_code"),
    ("COLOR_FRAG", 'W', "color_frag.h", "color_code"),
    ("FXAA_FRAG", 'W', "fxaa_frag.h", "fxaa_code"),
    ("TOON_FRAG", 'W', "toon_frag.h", "toon_code"),
    ("HDR_FRAG", 'W', "hdr_frag.h", "hdr_code"),
    ("NTSC_FRAG", 'W', "ntsc_frag.h", "ntsc_code"),
    ("CRT_FRAG", 'W', "crt_frag.h", "crt_code"),
    ("DEBAND_FRAG", 'W', "deband_frag.h", "deband_code"),
    ("SGSR_HALF_FRAG", 'W', "sgsr_half_frag.h", "sgsr_half_code"),
    ("SGSR_QUALITY_HALF_FRAG", 'W', "sgsr_quality_half_frag.h", "sgsr_quality_half_code"),
    ("NIS_LUMA_HALF_FRAG", 'W', "nis_luma_half_frag.h", "nis_luma_half_code"),
    ("NIS3_HALF_FRAG", 'W', "nis3_half_frag.h", "nis3_half_code"),
    ("FSR_EASU_HALF_FRAG", 'W', "fsr_easu_half_frag.h", "fsr_easu_half_code"),
    ("FSR_RCAS_HALF_FRAG", 'W', "fsr_rcas_half_frag.h", "fsr_rcas_half_code"),
    ("CAS_FFX_HALF_FRAG", 'W', "cas_ffx_half_frag.h", "cas_ffx_half_code"),
    ("NPU_X2_FRAG", 'W', "npu_x2_frag.h", "npu_x2_code"),
    ("HDR_ENCODE_FRAG", 'C', "hdr_encode_frag.h", "hdr_encode_code"),
    ("BLEND_VERT", 'C', "blend_vert.h", "blend_vert_code"),
    ("BLEND_FRAG", 'C', "blend_frag.h", "blend_frag_code"),
];

const NIS_COEF: &[(&str, &str)] = &[("NIS_COEF_SCALE", "kNisCoefScale"), ("NIS_COEF_USM", "kNisCoefUsm")];
const NIS_COEF_LEN: usize = 64 * 8;

fn body<'a>(text: &'a str, decl: &str, file: &Path) -> &'a str {
    let at = text.find(decl).unwrap_or_else(|| panic!("{}: no `{}`", file.display(), decl));
    let rest = &text[at + decl.len()..];
    let open = rest.find('{').unwrap_or_else(|| panic!("{}: `{}` has no {{", file.display(), decl));
    let close = rest[open..].find("};").unwrap_or_else(|| panic!("{}: `{}` has no }};", file.display(), decl));
    &rest[open + 1..open + close]
}

fn strip_line_comments(s: &str) -> String {
    s.lines().map(|l| l.split("//").next().unwrap_or("")).collect::<Vec<_>>().join("\n")
}

fn parse_words(text: &str, array: &str, file: &Path) -> Vec<u32> {
    let decl = format!("const uint32_t {array}[]");
    let b = strip_line_comments(body(text, &decl, file));
    let mut out = Vec::new();
    for tok in b.split(',') {
        let t = tok.trim();
        if t.is_empty() {
            continue;
        }
        let hex = t
            .strip_prefix("0x")
            .or_else(|| t.strip_prefix("0X"))
            .unwrap_or_else(|| panic!("{}: `{}`: token `{}` is not hex", file.display(), array, t));
        let v = u32::from_str_radix(hex, 16)
            .unwrap_or_else(|e| panic!("{}: `{}`: token `{}`: {}", file.display(), array, t, e));
        out.push(v);
    }
    assert!(out.len() >= 5, "{}: `{}`: only {} words", file.display(), array, out.len());
    assert_eq!(out[0], 0x0723_0203, "{}: `{}`: not SPIR-V (magic {:#x})", file.display(), array, out[0]);
    out
}

fn parse_floats(text: &str, array: &str, file: &Path) -> Vec<u32> {
    let decl = format!("static const float {array}[");
    let b = strip_line_comments(body(text, &decl, file));
    let mut out = Vec::new();
    for tok in b.split(',') {
        let t = tok.trim();
        if t.is_empty() {
            continue;
        }
        let num = t.strip_suffix('f').unwrap_or(t);
        let v: f32 = num
            .parse()
            .unwrap_or_else(|e| panic!("{}: `{}`: token `{}`: {}", file.display(), array, t, e));
        out.push(v.to_bits());
    }
    assert_eq!(out.len(), NIS_COEF_LEN, "{}: `{}`: {} values", file.display(), array, out.len());
    out
}

fn emit(out: &mut String, name: &str, words: &[u32], doc: &str) {
    let _ = writeln!(out, "#[doc = {doc:?}]");
    let _ = write!(out, "pub static {name}: [u32; {}] = [", words.len());
    for (i, w) in words.iter().enumerate() {
        if i % 8 == 0 {
            out.push_str("\n    ");
        }
        let _ = write!(out, "{w:#010x},");
    }
    out.push_str("\n];\n");
}

fn main() {
    let manifest = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let cpp = manifest.join("../..");
    let winlator = cpp.join("winlator");
    let comp = cpp.join("waylandcomp/src");
    let mut out = String::from("// @generated by fx/build.rs from the committed C SPIR-V headers. Do not edit.\n");
    let mut table = String::from("/// (name, source header, words) for the byte-identity tests.\n");
    table.push_str("#[cfg(test)]\npub static ALL: &[(&str, &str, &[u32])] = &[\n");
    for (name, dir, header, array) in SPIRV {
        let file = if *dir == 'W' { winlator.join(header) } else { comp.join(header) };
        println!("cargo:rerun-if-changed={}", file.display());
        let text = fs::read_to_string(&file).unwrap_or_else(|e| panic!("{}: {}", file.display(), e));
        let words = parse_words(&text, array, &file);
        let rel = if *dir == 'W' { format!("winlator/{header}") } else { format!("waylandcomp/src/{header}") };
        emit(&mut out, name, &words, &format!("SPIR-V `{array}` from {rel} ({} words).", words.len()));
        let _ = writeln!(table, "    ({name:?}, {rel:?}, &{name}),");
    }
    table.push_str("];\n");
    let coef_file = winlator.join("nis_coef.h");
    println!("cargo:rerun-if-changed={}", coef_file.display());
    let coef_text = fs::read_to_string(&coef_file).unwrap_or_else(|e| panic!("{}: {}", coef_file.display(), e));
    for (name, array) in NIS_COEF {
        let bits = parse_floats(&coef_text, array, &coef_file);
        emit(&mut out, name, &bits, &format!("`{array}` from winlator/nis_coef.h as f32 bit patterns."));
    }
    out.push_str(&table);
    println!("cargo:rerun-if-changed=build.rs");
    let dest = env::var_os("OUT_DIR").map(PathBuf::from).unwrap_or_else(|| panic!("cargo sets OUT_DIR")).join("spirv.rs");
    fs::write(&dest, out).unwrap_or_else(|e| panic!("{}: {}", dest.display(), e));
}
