// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The412Banner (win-fg, see licenses/LICENSE.win-fg). Model 3 optical flow
// adapted from AMD FidelityFX SDK FSR3 Optical Flow, MIT (licenses/NOTICE_FIDELITYFX_OPTICALFLOW.md).
//! The ten win-fg compute shaders: the committed SPIR-V of `winlator/winfg/embedded_shaders.hpp`,
//! decoded word for word by build.rs (nothing is recompiled).

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Shader {
    Luma,
    Downsample,
    Flow,
    Expand,
    FlowM4,
    ExpandM4,
    GmReduce,
    GmPrewarp,
    FlowReg,
    Synth,
}

#[cfg(test)]
pub const ALL: [Shader; 10] = [
    Shader::Luma,
    Shader::Downsample,
    Shader::Flow,
    Shader::Expand,
    Shader::FlowM4,
    Shader::ExpandM4,
    Shader::GmReduce,
    Shader::GmPrewarp,
    Shader::FlowReg,
    Shader::Synth,
];

macro_rules! spv {
    ($n:literal) => {
        include_bytes!(concat!(env!("OUT_DIR"), "/winfg_", $n, ".spv"))
    };
}

/// SPIR-V bytes (little-endian words) of `s`.
pub fn bytes(s: Shader) -> &'static [u8] {
    match s {
        Shader::Luma => spv!("of3_luma"),
        Shader::Downsample => spv!("of3_downsample"),
        Shader::Flow => spv!("of3_flow"),
        Shader::Expand => spv!("of3_expand"),
        Shader::FlowM4 => spv!("of3_flow_m4"),
        Shader::ExpandM4 => spv!("of3_expand_m4"),
        Shader::GmReduce => spv!("of3_gm_reduce"),
        Shader::GmPrewarp => spv!("of3_gm_prewarp"),
        Shader::FlowReg => spv!("of3_flowreg"),
        Shader::Synth => spv!("wfg_synth"),
    }
}

/// The header's array name (`<NAME>_SPV`).
#[cfg(test)]
pub fn header_name(s: Shader) -> &'static str {
    match s {
        Shader::Luma => "OF3_LUMA",
        Shader::Downsample => "OF3_DOWNSAMPLE",
        Shader::Flow => "OF3_FLOW",
        Shader::Expand => "OF3_EXPAND",
        Shader::FlowM4 => "OF3_FLOW_M4",
        Shader::ExpandM4 => "OF3_EXPAND_M4",
        Shader::GmReduce => "OF3_GM_REDUCE",
        Shader::GmPrewarp => "OF3_GM_PREWARP",
        Shader::FlowReg => "OF3_FLOWREG",
        Shader::Synth => "WFG_SYNTH",
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Independent decode of the committed C header (not build.rs's code path).
    fn header_words(text: &str, name: &str) -> (Vec<u32>, usize) {
        let open = format!("static const uint32_t {name}_SPV[] = {{");
        let start = text.find(&open).map(|p| p + open.len()).unwrap_or_else(|| panic!("{name} missing"));
        let end = start + text[start..].find("};").unwrap_or_else(|| panic!("{name} unterminated"));
        let words: Vec<u32> = text[start..end]
            .split(',')
            .map(str::trim)
            .filter(|t| !t.is_empty())
            .map(|t| u32::from_str_radix(t.trim_start_matches("0x").trim_end_matches('u'), 16).unwrap_or_else(|e| panic!("{t}: {e}")))
            .collect();
        let key = format!("{name}_LEN = ");
        let lp = text.find(&key).unwrap_or_else(|| panic!("{name}_LEN missing")) + key.len();
        let len: usize = text[lp..lp + text[lp..].find(';').unwrap_or(0)].trim().parse().unwrap_or(0);
        (words, len)
    }

    #[test]
    fn spirv_is_byte_identical_to_the_committed_header() {
        let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../winlator/winfg/embedded_shaders.hpp");
        let text = std::fs::read_to_string(path).unwrap_or_else(|e| panic!("{path}: {e}"));
        for s in ALL {
            let (words, len) = header_words(&text, header_name(s));
            assert_eq!(words.len(), len, "{} length", header_name(s));
            let expect: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
            assert_eq!(bytes(s), expect.as_slice(), "{} bytes differ", header_name(s));
            assert_eq!(&bytes(s)[..4], &0x0723_0203u32.to_le_bytes());
        }
    }
}
