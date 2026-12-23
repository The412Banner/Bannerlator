//! The Classic compositor's SPIR-V, extracted by build.rs from the committed C headers (same bytes),
//! plus the NIS coefficient banks of winlator/nis_coef.h as f32 bit patterns.

include!(concat!(env!("OUT_DIR"), "/spirv.rs"));

/// Bytes of the NIS coefficient uniform buffer (nis3.frag, set 1 binding 0): coef_scale then coef_usm,
/// 2048 bytes each = Classic's two memcpy()s into the 4 KB buffer.
pub(crate) fn nis_coef_bytes() -> Vec<u8> {
    NIS_COEF_SCALE.iter().chain(NIS_COEF_USM.iter()).flat_map(|w| w.to_ne_bytes()).collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    fn fnv1a64(words: &[u32]) -> u64 {
        let mut h: u64 = 0xcbf2_9ce4_8422_2325;
        for b in words.iter().flat_map(|w| w.to_le_bytes()) {
            h ^= u64::from(b);
            h = h.wrapping_mul(0x0000_0100_0000_01b3);
        }
        h
    }

    /// Word count + FNV-1a-64 of the bytes, produced by compiling the C headers themselves with the
    /// host C compiler (GCC 15.2, 2026-12-20: a C program that #includes every header and hashes
    /// `sizeof(array)` bytes). If a shader is regenerated on purpose (gen_shaders.sh), update its row.
    const C_REFERENCE: &[(&str, usize, u64)] = &[
        ("UPSCALE_VERT", 486, 0xa3e454a693270d2e),
        ("SGSR_FRAG", 3187, 0xc9451ba08e1a0dd4),
        ("SGSR_QUALITY_FRAG", 3647, 0x35f7202251361c21),
        ("NIS_FRAG", 9741, 0x55f1a5fccdd3d4bb),
        ("FSR_EASU_FRAG", 7218, 0x73368898dcf2f207),
        ("FSR_RCAS_FRAG", 3715, 0x470f7a3d180251eb),
        ("CAS_FRAG", 1415, 0x6cc32a8dfe77366d),
        ("COLOR_FRAG", 576, 0x900f69a55c3efe2e),
        ("FXAA_FRAG", 1286, 0x6467a4f4e42f0d0b),
        ("TOON_FRAG", 687, 0x8e7896dd81c82189),
        ("HDR_FRAG", 1353, 0x153964dd9322e49e),
        ("NTSC_FRAG", 1200, 0xa1d0efe4331f040d),
        ("CRT_FRAG", 587, 0x6e2be41744132db2),
        ("DEBAND_FRAG", 524, 0xfe07e916bdcb4953),
        ("SGSR_HALF_FRAG", 4205, 0xe0d0ceda7774aa2f),
        ("SGSR_QUALITY_HALF_FRAG", 4861, 0x71658e40753bdb4b),
        ("NIS_LUMA_HALF_FRAG", 425, 0xb179116d481c7dc7),
        ("NIS3_HALF_FRAG", 10873, 0xaa41e77bf2b57b78),
        ("FSR_EASU_HALF_FRAG", 9132, 0x22caee955ec774bc),
        ("FSR_RCAS_HALF_FRAG", 4687, 0xbe3cd136ab6f4d14),
        ("CAS_FFX_HALF_FRAG", 1677, 0x05866b3ab7413acf),
        ("NPU_X2_FRAG", 1250, 0x7e4048700649f3a0),
        ("HDR_ENCODE_FRAG", 2217, 0xadda4b7ceb876b49),
        ("BLEND_VERT", 402, 0x8e9804c90039e7a6),
        ("BLEND_FRAG", 138, 0x1944650a168e1f10),
        ("NIS_COEF_SCALE", 512, 0x027b94eab6fc6be4),
        ("NIS_COEF_USM", 512, 0xfbf83d2473ce217e),
    ];

    fn embedded(name: &str) -> Option<&'static [u32]> {
        match name {
            "NIS_COEF_SCALE" => Some(&NIS_COEF_SCALE),
            "NIS_COEF_USM" => Some(&NIS_COEF_USM),
            _ => ALL.iter().find(|(n, _, _)| *n == name).map(|(_, _, w)| *w),
        }
    }

    #[test]
    fn spirv_identical_to_c_compiled_headers() {
        assert_eq!(ALL.len() + 2, C_REFERENCE.len(), "every embedded array has a reference row");
        for (name, words, hash) in C_REFERENCE {
            let got = embedded(name).unwrap_or_else(|| panic!("{name} not embedded"));
            assert_eq!(got.len(), *words, "{name}: word count");
            assert_eq!(fnv1a64(got), *hash, "{name}: bytes differ from the C build");
        }
    }

    #[test]
    fn spirv_magic_and_header() {
        for (name, _, w) in ALL {
            assert_eq!(w[0], 0x0723_0203, "{name}: magic");
            assert!(w[1] >> 16 == 1 && (w[1] >> 8 & 0xff) <= 6, "{name}: version {:#x}", w[1]);
            assert!(w[3] > 0, "{name}: id bound");
            assert_eq!(w[4], 0, "{name}: schema");
        }
    }

    /// A second, independent parse of the headers at test time (simple tokenizer) must give the
    /// embedded words exactly.
    #[test]
    fn spirv_reparse_matches() {
        let cpp = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../..");
        for (name, rel, words) in ALL {
            let text = std::fs::read_to_string(cpp.join(rel)).unwrap_or_else(|e| panic!("{rel}: {e}"));
            let open = text.find('{').unwrap_or_else(|| panic!("{rel}"));
            let close = text.rfind("};").unwrap_or_else(|| panic!("{rel}"));
            let parsed: Vec<u32> = text[open + 1..close]
                .split(|c: char| c == ',' || c.is_whitespace())
                .filter(|t| !t.is_empty())
                .map(|t| u32::from_str_radix(t.trim_start_matches("0x"), 16).unwrap_or_else(|e| panic!("{rel} {t}: {e}")))
                .collect();
            assert_eq!(parsed.as_slice(), *words, "{name} ({rel})");
        }
    }

    #[test]
    fn nis_coef_buffer_layout() {
        let b = nis_coef_bytes();
        assert_eq!(b.len(), 4096, "Classic's 4096-byte buffer");
        // phase 0 of coef_scale = {0,0,1,0, 0,0,0,0}; phase 1 = {0.0029, -0.0127, 1.0, ...}.
        let f = |i: usize| f32::from_bits(NIS_COEF_SCALE[i]);
        assert_eq!((f(0), f(2), f(8), f(9), f(10)), (0.0, 1.0, 0.0029, -0.0127, 1.0));
        assert_eq!(&b[0..4], &0.0f32.to_ne_bytes());
        assert_eq!(&b[2048..2052], &NIS_COEF_USM[0].to_ne_bytes());
    }

    /// Optional extra: the Khronos validator accepts every module (skipped when spirv-val is absent).
    #[test]
    fn spirv_val_accepts_all() {
        let ok = std::process::Command::new("spirv-val").arg("--version").output().is_ok();
        if !ok {
            eprintln!("spirv-val not installed: skipped");
            return;
        }
        let dir = std::env::temp_dir().join(format!("bwl_fx_spv_{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap_or_else(|e| panic!("{e}"));
        for (name, _, w) in ALL {
            let p = dir.join(format!("{name}.spv"));
            let bytes: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
            std::fs::write(&p, bytes).unwrap_or_else(|e| panic!("{e}"));
            let out = std::process::Command::new("spirv-val")
                .args(["--target-env", "vulkan1.0"])
                .arg(&p)
                .output()
                .unwrap_or_else(|e| panic!("{e}"));
            assert!(out.status.success(), "{name}: {}", String::from_utf8_lossy(&out.stderr));
        }
        let _ = std::fs::remove_dir_all(&dir);
    }
}
