// SPDX-License-Identifier: GPL-3.0-or-later
//! The on-device LSFG SPIR-V cache (read side of `winlator/lsfg/lsfg_dll.cpp`, derived from
//! WinNative's lsfg_dll.c, GPL-3.0-or-later; LSFG port credited to Camille LaVey / the Eden
//! Emulator Project, following upstream lsfg-vk by PancakeTAS).
//!
//! The cache is written by the app (`LsfgNative.ensureCache` → libvulkan_renderer's
//! `lsfg::buildCache`, which runs DXVK's vendored DXBC translator once per Lossless.dll). The
//! compositor only reads it, so no translator lives in this crate and the modules are handed
//! to the driver exactly as the app wrote them.
//!
//! Layout (native little-endian, no padding):
//! ```text
//! u32 magic = 0x4C534642 ("BFSL") | u32 version (1 or 2) | u64 sourceSize | u64 sourceHash
//! u32 moduleCount                 | u32 variant (0 none, 1 spirv-fp16, 2 spirv-fp32, 3 dxbc)
//! version 2 only: u32 lsfg4State | u32 lsfg4Fp32 | u32 lsfg4Fp16 | u32 fp16Abi
//! moduleCount x { u32 id | u32 wordCount (1..=16M) | wordCount x u32 SPIR-V }
//! ```
//! Version 1 holds the 25 modules of the 3.1 chain. Version 2 adds the LSFG 4 modules when the
//! DLL has them: ids 401-432 at full precision and, for the stages `liblsfg4fp16.so` converted, a
//! half-precision copy at [`LSFG4_FP16_ID_BASE`] + id. Version 3 (the app writes it now) also
//! carries half-precision copies of the 3.1 chain at [`LSFG31_FP16_ID_BASE`] + id.

pub const CACHE_MAGIC: u32 = 0x4C53_4642;
pub const CACHE_VERSION_V1: u32 = 1;
pub const CACHE_VERSION_V2: u32 = 2;
pub const CACHE_VERSION: u32 = 3;
pub const HEADER_SIZE: usize = 32;
pub const EXT_SIZE: usize = 16;
const MAX_SPIRV_WORDS: u32 = 16 * 1024 * 1024;

pub const SPIRV_MAGIC: u32 = 0x0723_0203;
pub const SPIRV_14: u32 = 0x0001_0400;
pub const SPIRV_15: u32 = 0x0001_0500;
pub const SPIRV_16: u32 = 0x0001_0600;

pub const SHADER_MIPMAPS: u32 = 255;
pub const SHADER_GENERATE: u32 = 256;
pub const SHADER_CHAIN_FIRST: u32 = 280;
pub const SHADER_CHAIN_LAST: u32 = 302;
pub const SHADER_COUNT: usize = 25;

pub const LSFG4_FIRST: u32 = 401;
pub const LSFG4_LAST: u32 = 432;
pub const LSFG4_COUNT: usize = 32;
pub const LSFG4_FP16_ID_BASE: u32 = 0x10000;
pub const LSFG31_FP16_ID_BASE: u32 = 0x20000;

/// `lsfg::Lsfg4State`: what the cache holds of LSFG 4.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Lsfg4State {
    /// Not built: a version 1 cache, or a DLL without LSFG 4 (older than Lossless Scaling 3.3).
    Absent,
    Ready,
    Incomplete,
    TranslationFailed,
    Invalid,
}

impl Lsfg4State {
    fn from_u32(v: u32) -> Lsfg4State {
        match v {
            1 => Lsfg4State::Ready,
            2 => Lsfg4State::Incomplete,
            3 => Lsfg4State::TranslationFailed,
            4 => Lsfg4State::Invalid,
            _ => Lsfg4State::Absent,
        }
    }
    /// Why LSFG 4 is not in the cache, for the session log.
    pub fn why_not(self) -> &'static str {
        match self {
            Lsfg4State::Ready => "ready",
            Lsfg4State::Absent => "the Lossless.dll has no LSFG 4 shaders (Lossless Scaling 3.3 or newer has them)",
            Lsfg4State::Incomplete => "the Lossless.dll has only some of the 32 LSFG 4 shaders",
            Lsfg4State::TranslationFailed => "an LSFG 4 shader failed DXBC to SPIR-V translation",
            Lsfg4State::Invalid => "an LSFG 4 shader failed SPIR-V validation",
        }
    }
}

/// `lsfg::DllStatus` (only the values the read side produces matter here).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DllStatus {
    NotInstalled,
    MissingShaders,
    CacheUnusable,
}

pub fn status_name(s: DllStatus) -> &'static str {
    match s {
        DllStatus::NotInstalled => "not installed",
        DllStatus::MissingShaders => "missing shaders",
        DllStatus::CacheUnusable => "cache unusable",
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Variant {
    None,
    SpirvFp16,
    SpirvFp32,
    DxbcTranslated,
}

impl Variant {
    fn from_u32(v: u32) -> Variant {
        match v {
            1 => Variant::SpirvFp16,
            2 => Variant::SpirvFp32,
            3 => Variant::DxbcTranslated,
            _ => Variant::None,
        }
    }
    pub fn name(self) -> &'static str {
        match self {
            Variant::SpirvFp16 => "spirv-fp16",
            Variant::SpirvFp32 => "spirv-fp32",
            Variant::DxbcTranslated => "dxbc-translated",
            Variant::None => "none",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Module {
    pub id: u32,
    pub words: Vec<u32>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ModuleSet {
    /// The 25 modules of the 3.1 chain.
    pub modules: Vec<Module>,
    pub variant: Variant,
    /// LSFG 4 at full precision: all 32 (ids 401-432, in id order) or none.
    pub lsfg4: Vec<Module>,
    /// Half-precision LSFG 4 modules, by their plain id (401-432); only the converted stages.
    pub lsfg4_fp16: Vec<Module>,
    pub lsfg4_state: Lsfg4State,
    /// Half-precision 3.1 modules, by their plain id (only the converted ones).
    pub v31_fp16: Vec<Module>,
    /// `liblsfg4fp16.so` ABI the cache was built with; 0 = the library was not there (no half
    /// precision, no SPIR-V validation at build time).
    pub fp16_abi: u32,
}

/// The canonical 25 shader ids: 255, 256, 280..=302.
pub fn shader_ids() -> Vec<u32> {
    let mut v = vec![SHADER_MIPMAPS, SHADER_GENERATE];
    v.extend(SHADER_CHAIN_FIRST..=SHADER_CHAIN_LAST);
    v
}

impl ModuleSet {
    pub fn find(&self, id: u32) -> Option<&[u32]> {
        self.modules.iter().find(|m| m.id == id).map(|m| m.words.as_slice())
    }
    pub fn complete(&self) -> bool {
        self.modules.len() == SHADER_COUNT && shader_ids().iter().all(|id| self.find(*id).is_some())
    }
    /// All 32 LSFG 4 modules are there.
    pub fn lsfg4_complete(&self) -> bool {
        self.lsfg4.len() == LSFG4_COUNT && (LSFG4_FIRST..=LSFG4_LAST).all(|id| self.lsfg4.iter().any(|m| m.id == id))
    }
}

fn u32_at(b: &[u8], off: usize) -> Option<u32> {
    b.get(off..off + 4).map(|s| u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

/// Parse a whole cache file (Classic `loadModules`). Bytes after the last module are ignored,
/// as `fread` ignores them. Ids outside the 3.1 chain and LSFG 4 are skipped.
pub fn parse(bytes: &[u8]) -> Result<ModuleSet, DllStatus> {
    let magic = u32_at(bytes, 0).ok_or(DllStatus::CacheUnusable)?;
    let version = u32_at(bytes, 4).ok_or(DllStatus::CacheUnusable)?;
    let count = u32_at(bytes, 24).ok_or(DllStatus::CacheUnusable)?;
    let variant = u32_at(bytes, 28).ok_or(DllStatus::CacheUnusable)?;
    let v1 = version == CACHE_VERSION_V1 && count as usize == SHADER_COUNT;
    let v2 = (version == CACHE_VERSION || version == CACHE_VERSION_V2) && count as usize >= SHADER_COUNT;
    if magic != CACHE_MAGIC || !(v1 || v2) {
        return Err(DllStatus::CacheUnusable);
    }
    let mut set = ModuleSet {
        modules: Vec::with_capacity(SHADER_COUNT),
        variant: Variant::from_u32(variant),
        lsfg4: Vec::new(),
        lsfg4_fp16: Vec::new(),
        lsfg4_state: Lsfg4State::Absent,
        v31_fp16: Vec::new(),
        fp16_abi: 0,
    };
    let mut off = HEADER_SIZE;
    if v2 {
        set.lsfg4_state = Lsfg4State::from_u32(u32_at(bytes, off).ok_or(DllStatus::CacheUnusable)?);
        set.fp16_abi = u32_at(bytes, off + 12).ok_or(DllStatus::CacheUnusable)?;
        off += EXT_SIZE;
    }
    let base = shader_ids();
    for _ in 0..count {
        let id = u32_at(bytes, off).ok_or(DllStatus::CacheUnusable)?;
        let wc = u32_at(bytes, off + 4).ok_or(DllStatus::CacheUnusable)?;
        if wc == 0 || wc > MAX_SPIRV_WORDS {
            return Err(DllStatus::CacheUnusable);
        }
        off += 8;
        let len = wc as usize * 4;
        let body = bytes.get(off..off + len).ok_or(DllStatus::CacheUnusable)?;
        off += len;
        let words = || body.chunks_exact(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect();
        if base.contains(&id) {
            set.modules.push(Module { id, words: words() });
        } else if (LSFG4_FIRST..=LSFG4_LAST).contains(&id) {
            set.lsfg4.push(Module { id, words: words() });
        } else if id > LSFG31_FP16_ID_BASE && base.contains(&(id - LSFG31_FP16_ID_BASE)) {
            set.v31_fp16.push(Module { id: id - LSFG31_FP16_ID_BASE, words: words() });
        } else if id > LSFG4_FP16_ID_BASE && (LSFG4_FIRST..=LSFG4_LAST).contains(&(id - LSFG4_FP16_ID_BASE)) {
            set.lsfg4_fp16.push(Module { id: id - LSFG4_FP16_ID_BASE, words: words() });
        }
    }
    if !set.complete() {
        return Err(DllStatus::MissingShaders);
    }
    // LSFG 4 is all or nothing; a partial set (never written by the app) counts as absent.
    if !set.lsfg4_complete() {
        set.lsfg4.clear();
        set.lsfg4_fp16.clear();
        if set.lsfg4_state == Lsfg4State::Ready {
            set.lsfg4_state = Lsfg4State::Incomplete;
        }
    }
    set.lsfg4.sort_by_key(|m| m.id);
    set.lsfg4_fp16.sort_by_key(|m| m.id);
    set.lsfg4_fp16.dedup_by_key(|m| m.id);
    set.v31_fp16.sort_by_key(|m| m.id);
    set.v31_fp16.dedup_by_key(|m| m.id);
    Ok(set)
}

/// Read and parse the cache at `path`.
pub fn load(path: &str) -> Result<ModuleSet, DllStatus> {
    if path.is_empty() {
        return Err(DllStatus::CacheUnusable);
    }
    let bytes = std::fs::read(path).map_err(|_| DllStatus::NotInstalled)?;
    parse(&bytes)
}

// ---- SPIR-V version lowering (Vulkan 1.1/1.2 compat; unused while the device is 1.3) --------

const OP_FUNCTION: u32 = 54;
const OP_EXTENSION: u32 = 10;
const OP_EXT_INST_IMPORT: u32 = 11;
const OP_MEMORY_MODEL: u32 = 14;
const OP_CAPABILITY: u32 = 17;
const CAP_VULKAN_MEMORY_MODEL: u32 = 5345;
const CAP_VULKAN_MEMORY_MODEL_DEVICE_SCOPE: u32 = 5346;
const CAP_DEMOTE_TO_HELPER_INVOCATION: u32 = 5379;
const HEADER_WORDS: usize = 5;

fn encode_op_extension(name: &str) -> Vec<u32> {
    let mut bytes = name.as_bytes().to_vec();
    bytes.push(0);
    while bytes.len() % 4 != 0 {
        bytes.push(0);
    }
    let str_words = bytes.len() / 4;
    let mut ins = vec![(((1 + str_words) as u32) << 16) | OP_EXTENSION];
    ins.extend(bytes.chunks_exact(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])));
    ins
}

fn has_op_extension(w: &[u32], name: &str) -> bool {
    let mut off = HEADER_WORDS;
    while off < w.len() {
        let length = (w[off] >> 16) as usize;
        let opcode = w[off] & 0xFFFF;
        if length == 0 || off + length > w.len() {
            return false;
        }
        if opcode == OP_FUNCTION || opcode == OP_MEMORY_MODEL {
            break;
        }
        if opcode == OP_EXTENSION && length >= 2 {
            let bytes: Vec<u8> = w[off + 1..off + length].iter().flat_map(|x| x.to_le_bytes()).collect();
            let s = bytes.split(|b| *b == 0).next().unwrap_or(&[]);
            if s == name.as_bytes() {
                return true;
            }
        }
        off += length;
    }
    false
}

/// Classic `downgradeSpirv`: lower a DXBC-translated module's declared version to `target`
/// (1.4 or 1.5); 1.4 additionally declares SPV_KHR_vulkan_memory_model when the module uses the
/// memory model. False (module untouched) for malformed modules, targets below 1.4, or modules
/// declaring DemoteToHelperInvocation.
pub fn downgrade_spirv(w: &mut Vec<u32>, target: u32) -> bool {
    if w.len() < HEADER_WORDS || w[0] != SPIRV_MAGIC {
        return false;
    }
    if target < SPIRV_14 {
        return false;
    }
    if w[1] <= target {
        return true;
    }
    let mut need_memory_model = false;
    let mut insert_at = HEADER_WORDS;
    let mut off = HEADER_WORDS;
    while off < w.len() {
        let length = (w[off] >> 16) as usize;
        let opcode = w[off] & 0xFFFF;
        if length == 0 || off + length > w.len() {
            return false;
        }
        if opcode == OP_CAPABILITY && length >= 2 {
            let cap = w[off + 1];
            if cap == CAP_VULKAN_MEMORY_MODEL || cap == CAP_VULKAN_MEMORY_MODEL_DEVICE_SCOPE {
                need_memory_model = true;
            }
            if cap == CAP_DEMOTE_TO_HELPER_INVOCATION {
                return false;
            }
            insert_at = off + length;
        } else if opcode == OP_EXTENSION {
            insert_at = off + length;
        } else if opcode == OP_EXT_INST_IMPORT || opcode == OP_MEMORY_MODEL || opcode == OP_FUNCTION {
            break;
        }
        off += length;
    }
    if target < SPIRV_15 && need_memory_model && !has_op_extension(w, "SPV_KHR_vulkan_memory_model") {
        let e = encode_op_extension("SPV_KHR_vulkan_memory_model");
        let tail = w.split_off(insert_at);
        w.extend(e);
        w.extend(tail);
    }
    w[1] = target;
    true
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    fn push_module(b: &mut Vec<u8>, id: u32, words: &[u32]) {
        b.extend(id.to_le_bytes());
        b.extend((words.len() as u32).to_le_bytes());
        for w in words {
            b.extend(w.to_le_bytes());
        }
    }

    /// A version 1 cache as `lsfg::buildCache` wrote it before LSFG 4 (`writeCache`).
    pub fn build_cache(set: &ModuleSet, variant_raw: u32, count_override: Option<u32>) -> Vec<u8> {
        let mut b = Vec::new();
        b.extend(CACHE_MAGIC.to_le_bytes());
        b.extend(CACHE_VERSION_V1.to_le_bytes());
        b.extend(311_000_000u64.to_le_bytes());
        b.extend(0x1234_5678_9abc_def0u64.to_le_bytes());
        b.extend(count_override.unwrap_or(set.modules.len() as u32).to_le_bytes());
        b.extend(variant_raw.to_le_bytes());
        for m in &set.modules {
            push_module(&mut b, m.id, &m.words);
        }
        b
    }

    /// A version 2 cache as `lsfg::buildCache` writes it now: header, CacheExt, the 3.1 modules,
    /// LSFG 4 full precision, then the half-precision copies at LSFG4_FP16_ID_BASE + id.
    pub fn build_cache_v2(set: &ModuleSet, state: u32, abi: u32) -> Vec<u8> {
        let count = set.modules.len() + set.lsfg4.len() + set.lsfg4_fp16.len() + set.v31_fp16.len();
        let mut b = Vec::new();
        b.extend(CACHE_MAGIC.to_le_bytes());
        b.extend(CACHE_VERSION.to_le_bytes());
        b.extend(6_267_904u64.to_le_bytes());
        b.extend(0x0fed_cba9_8765_4321u64.to_le_bytes());
        b.extend((count as u32).to_le_bytes());
        b.extend(3u32.to_le_bytes());
        b.extend(state.to_le_bytes());
        b.extend((set.lsfg4.len() as u32).to_le_bytes());
        b.extend((set.lsfg4_fp16.len() as u32).to_le_bytes());
        b.extend(abi.to_le_bytes());
        for m in &set.modules {
            push_module(&mut b, m.id, &m.words);
        }
        for m in &set.lsfg4 {
            push_module(&mut b, m.id, &m.words);
        }
        for m in &set.lsfg4_fp16 {
            push_module(&mut b, LSFG4_FP16_ID_BASE + m.id, &m.words);
        }
        for m in &set.v31_fp16 {
            push_module(&mut b, LSFG31_FP16_ID_BASE + m.id, &m.words);
        }
        b
    }

    fn fake_module(id: u32) -> Module {
        Module { id, words: vec![SPIRV_MAGIC, SPIRV_16, 0x000a_0000, 40 + id, 0, 0x0002_0011, id] }
    }

    pub fn fake_set() -> ModuleSet {
        ModuleSet {
            modules: shader_ids().into_iter().map(fake_module).collect(),
            variant: Variant::DxbcTranslated,
            lsfg4: Vec::new(),
            lsfg4_fp16: Vec::new(),
            lsfg4_state: Lsfg4State::Absent,
            v31_fp16: Vec::new(),
            fp16_abi: 0,
        }
    }

    pub fn fake_set_v2() -> ModuleSet {
        let mut s = fake_set();
        s.lsfg4 = (LSFG4_FIRST..=LSFG4_LAST).map(fake_module).collect();
        s.lsfg4_fp16 = (LSFG4_FIRST..=LSFG4_LAST).filter(|id| ![401, 403, 404, 432].contains(id)).map(fake_module).collect();
        s.lsfg4_state = Lsfg4State::Ready;
        s.fp16_abi = 1;
        s.v31_fp16 = shader_ids().into_iter().filter(|id| *id != SHADER_MIPMAPS && *id != SHADER_GENERATE).map(fake_module).collect();
        s
    }

    #[test]
    fn header_is_32_bytes() {
        let mut empty = fake_set();
        empty.modules.clear();
        empty.variant = Variant::None;
        assert_eq!(build_cache(&empty, 0, None).len(), HEADER_SIZE);
        assert_eq!(build_cache_v2(&empty, 0, 0).len(), HEADER_SIZE + EXT_SIZE);
    }

    #[test]
    fn version_2_round_trip_with_lsfg4() {
        let set = fake_set_v2();
        let got = parse(&build_cache_v2(&set, 1, 1)).expect("v2 cache");
        assert_eq!(got, set);
        assert!(got.lsfg4_complete());
        assert_eq!(got.lsfg4_fp16.len(), 28);
        assert_eq!(got.v31_fp16.len(), 23);
        assert_eq!(got.lsfg4_state, Lsfg4State::Ready);
        // Without LSFG 4 (a DLL older than 3.3): still a good 3.1 cache.
        let mut old = fake_set();
        old.lsfg4_state = Lsfg4State::Absent;
        let got = parse(&build_cache_v2(&old, 0, 1)).expect("v2 without LSFG 4");
        assert!(!got.lsfg4_complete());
        assert_eq!(got.lsfg4_state, Lsfg4State::Absent);
        assert!(got.complete());
        // A partial LSFG 4 set is dropped and reported incomplete; 3.1 stays.
        let mut partial = fake_set_v2();
        partial.lsfg4.pop();
        let got = parse(&build_cache_v2(&partial, 1, 1)).expect("v2 partial");
        assert!(got.lsfg4.is_empty() && got.lsfg4_fp16.is_empty());
        assert_eq!(got.lsfg4_state, Lsfg4State::Incomplete);
        // A version 2 cache (no 3.1 half precision written yet) parses the same way.
        let mut v2 = build_cache_v2(&set, 1, 1);
        v2[4] = 2;
        assert!(parse(&v2).is_ok());
        // The C++ order of a v1 cache still parses (3.1 only).
        let got = parse(&build_cache(&fake_set(), 3, None)).expect("v1");
        assert!(got.lsfg4.is_empty());
        assert_eq!(got.lsfg4_state, Lsfg4State::Absent);
        // A v2 cache missing a 3.1 module is unusable for both models.
        let mut no31 = fake_set_v2();
        no31.modules.pop();
        assert_eq!(parse(&build_cache_v2(&no31, 1, 1)), Err(DllStatus::MissingShaders));
    }

    #[test]
    fn parses_what_build_cache_writes_byte_for_byte() {
        let set = fake_set();
        let bytes = build_cache(&set, 3, None);
        let got = parse(&bytes).expect("valid cache");
        assert_eq!(got, set);
        // The SPIR-V words handed to the driver are the cached bytes unchanged.
        let mut off = HEADER_SIZE;
        for m in &got.modules {
            let wc = m.words.len();
            let raw = &bytes[off + 8..off + 8 + wc * 4];
            let re: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
            assert_eq!(raw, re.as_slice());
            off += 8 + wc * 4;
        }
        // Trailing bytes are ignored, as fread ignores them.
        let mut longer = bytes.clone();
        longer.extend([1, 2, 3]);
        assert!(parse(&longer).is_ok());
    }

    #[test]
    fn rejects_bad_caches() {
        let set = fake_set();
        let good = build_cache(&set, 3, None);
        let mut bad_magic = good.clone();
        bad_magic[0] ^= 1;
        assert_eq!(parse(&bad_magic), Err(DllStatus::CacheUnusable));
        let mut bad_version = good.clone();
        bad_version[4] = 3;
        assert_eq!(parse(&bad_version), Err(DllStatus::CacheUnusable));
        assert_eq!(parse(&build_cache(&set, 3, Some(24))), Err(DllStatus::CacheUnusable));
        assert_eq!(parse(&good[..good.len() - 1]), Err(DllStatus::CacheUnusable), "truncated");
        assert_eq!(parse(&good[..10]), Err(DllStatus::CacheUnusable));
        // A zero word count.
        let mut zero = good.clone();
        zero[HEADER_SIZE + 4..HEADER_SIZE + 8].copy_from_slice(&0u32.to_le_bytes());
        assert_eq!(parse(&zero), Err(DllStatus::CacheUnusable));
        // 25 modules but one id duplicated → incomplete.
        let mut dup = fake_set();
        dup.modules[1].id = dup.modules[0].id;
        assert_eq!(parse(&build_cache(&dup, 3, None)), Err(DllStatus::MissingShaders));
        assert_eq!(load(""), Err(DllStatus::CacheUnusable));
        assert_eq!(load("/nonexistent/shaders.cache"), Err(DllStatus::NotInstalled));
    }

    #[test]
    fn variant_names_match_classic() {
        assert_eq!(Variant::from_u32(3).name(), "dxbc-translated");
        assert_eq!(Variant::from_u32(1).name(), "spirv-fp16");
        assert_eq!(Variant::from_u32(2).name(), "spirv-fp32");
        assert_eq!(Variant::from_u32(9).name(), "none");
        assert_eq!(status_name(DllStatus::MissingShaders), "missing shaders");
    }

    #[test]
    fn downgrade_lowers_and_declares_memory_model() {
        // header + OpCapability Shader + OpCapability VulkanMemoryModel + OpMemoryModel + OpFunction
        let mut w = vec![
            SPIRV_MAGIC,
            SPIRV_16,
            0,
            10,
            0,
            (2 << 16) | OP_CAPABILITY,
            1,
            (2 << 16) | OP_CAPABILITY,
            CAP_VULKAN_MEMORY_MODEL,
            (3 << 16) | OP_MEMORY_MODEL,
            0,
            3,
            (5 << 16) | OP_FUNCTION,
            1,
            2,
            0,
            3,
        ];
        let mut w15 = w.clone();
        assert!(downgrade_spirv(&mut w15, SPIRV_15));
        assert_eq!(w15[1], SPIRV_15);
        assert_eq!(w15.len(), w.len(), "1.5 has the memory model in core");
        assert!(downgrade_spirv(&mut w, SPIRV_14));
        assert_eq!(w[1], SPIRV_14);
        assert!(has_op_extension(&w, "SPV_KHR_vulkan_memory_model"));
        assert_eq!(w[9] & 0xFFFF, OP_EXTENSION, "inserted after the capabilities");
        // Already low enough: untouched.
        let mut same = w.clone();
        assert!(downgrade_spirv(&mut same, SPIRV_16));
        assert_eq!(same, w);
        // Demote-to-helper cannot be lowered.
        let mut demote = vec![SPIRV_MAGIC, SPIRV_16, 0, 1, 0, (2 << 16) | OP_CAPABILITY, CAP_DEMOTE_TO_HELPER_INVOCATION];
        assert!(!downgrade_spirv(&mut demote, SPIRV_14));
        assert_eq!(demote[1], SPIRV_16);
        assert!(!downgrade_spirv(&mut vec![1, 2, 3], SPIRV_14));
        assert!(!downgrade_spirv(&mut vec![SPIRV_MAGIC, SPIRV_16, 0, 1, 0], 0x0001_0300));
    }
}
