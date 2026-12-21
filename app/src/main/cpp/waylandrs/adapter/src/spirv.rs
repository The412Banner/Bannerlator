//! The Classic adapter's SPIR-V edits for Arm's own Mali driver (Pipetto spirv_patcher.cpp, called from
//! wrapper_CreateShaderModule for VK_DRIVER_ID_ARM_PROPRIETARY; map section 3.5):
//! - a bool-vector OpConstantComposite whose constituents are all spec constants becomes
//!   OpSpecConstantComposite (WRAPPER_NO_PATCH_OPCONSTCOMP=1 turns it off; the app sets it for DXVK Sarek);
//! - the ClipDistance / CullDistance capabilities and BuiltIn decorations are removed (pairs with the faked
//!   shaderClipDistance / shaderCullDistance features; WRAPPER_NO_REMOVE_CLIP_DISTANCE=1 turns it off).
//! Fixed against Classic: the walk is bounded by the word count (Classic passed the byte count to the first
//! pass and read past the module), and a module without the SPIR-V magic is left alone.
//! With WRAPPER_LOG_LEVEL=shader every module is dumped after the edits, on any driver.

use crate::device::device;
use crate::env;
use crate::log::{info, once};
use crate::wlog;
use ash::vk;

const MAGIC: u32 = 0x0723_0203;
const OP_CAPABILITY: u32 = 17;
const OP_TYPE_BOOL: u32 = 20;
const OP_TYPE_VECTOR: u32 = 23;
const OP_CONSTANT_COMPOSITE: u32 = 44;
const OP_SPEC_CONSTANT_TRUE: u32 = 48;
const OP_SPEC_CONSTANT_FALSE: u32 = 49;
const OP_SPEC_CONSTANT: u32 = 50;
const OP_SPEC_CONSTANT_COMPOSITE: u32 = 51;
const OP_DECORATE: u32 = 71;
const DECORATION_BUILTIN: u32 = 11;
const BUILTIN_CLIP: u32 = 3;
const BUILTIN_CULL: u32 = 4;
const CAP_CLIP: u32 = 32;
const CAP_CULL: u32 = 33;

/// Instructions after the 5-word header: (offset, word count, opcode). Stops at a malformed one.
fn instructions(code: &[u32]) -> Vec<(usize, usize, u32)> {
    let mut v = Vec::new();
    let mut o = 5;
    while o < code.len() {
        let len = (code[o] >> 16) as usize;
        if len == 0 || o + len > code.len() {
            break;
        }
        v.push((o, len, code[o] & 0xFFFF));
        o += len;
    }
    v
}

/// patch_OpConstantComposite_to_OpSpecConstantComposite; returns how many were rewritten.
pub fn patch_bool_spec_composites(code: &mut [u32]) -> usize {
    use std::collections::{HashMap, HashSet};
    let mut bools = HashSet::new();
    let mut bool_vectors: HashMap<u32, u32> = HashMap::new();
    let mut specs = HashSet::new();
    let mut n = 0;
    for (o, len, op) in instructions(code) {
        match op {
            OP_TYPE_BOOL if len >= 2 => {
                bools.insert(code[o + 1]);
            }
            OP_TYPE_VECTOR if len >= 4 => {
                if bools.contains(&code[o + 2]) {
                    bool_vectors.insert(code[o + 1], code[o + 3]);
                }
            }
            OP_SPEC_CONSTANT_TRUE | OP_SPEC_CONSTANT_FALSE | OP_SPEC_CONSTANT if len >= 3 => {
                specs.insert(code[o + 2]);
            }
            OP_CONSTANT_COMPOSITE if len >= 3 => {
                if let Some(&count) = bool_vectors.get(&code[o + 1]) {
                    let count = count as usize;
                    if count <= len - 3 && (0..count).all(|i| specs.contains(&code[o + 3 + i])) {
                        code[o] = (code[o] & !0xFFFF) | OP_SPEC_CONSTANT_COMPOSITE;
                        n += 1;
                    }
                }
            }
            _ => {}
        }
    }
    n
}

/// remove_ClipDistance_CullDistance: None when there is nothing to remove.
pub fn remove_clip_cull(code: &[u32]) -> Option<Vec<u32>> {
    let drop: Vec<(usize, usize)> = instructions(code)
        .into_iter()
        .filter(|(o, len, op)| match *op {
            OP_CAPABILITY => *len >= 2 && (code[o + 1] == CAP_CLIP || code[o + 1] == CAP_CULL),
            OP_DECORATE => *len >= 4 && code[o + 2] == DECORATION_BUILTIN && (code[o + 3] == BUILTIN_CLIP || code[o + 3] == BUILTIN_CULL),
            _ => false,
        })
        .map(|(o, len, _)| (o, len))
        .collect();
    if drop.is_empty() {
        return None;
    }
    let mut out = Vec::with_capacity(code.len());
    let mut at = 0;
    for (o, len) in drop {
        out.extend_from_slice(&code[at..o]);
        at = o + len;
    }
    out.extend_from_slice(&code[at..]);
    Some(out)
}

/// Whether vkCreateShaderModule must go through the adapter for this driver.
pub fn wanted(arm_blob: bool) -> bool {
    let cfg = env::get();
    (arm_blob && !(cfg.no_patch_opconstcomp && cfg.no_remove_clip_distance)) || wlog::enabled(wlog::SHADER)
}

/// The edited module for the Arm blob (None = unchanged).
pub fn edit(code: &[u32]) -> Option<Vec<u32>> {
    if code.len() < 5 || code[0] != MAGIC {
        return None;
    }
    let cfg = env::get();
    let mut v = code.to_vec();
    let mut changed = false;
    if !cfg.no_patch_opconstcomp && patch_bool_spec_composites(&mut v) > 0 {
        changed = true;
    }
    if !cfg.no_remove_clip_distance {
        if let Some(n) = remove_clip_cull(&v) {
            v = n;
            changed = true;
        }
    }
    changed.then_some(v)
}

pub unsafe extern "system" fn create_shader_module(
    h: vk::Device,
    ci: *const vk::ShaderModuleCreateInfo,
    alloc: *const vk::AllocationCallbacks,
    out: *mut vk::ShaderModule,
) -> vk::Result {
    // SAFETY: h is ours; ci a valid app create info with codeSize bytes of code.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(f) = dev.f.create_shader_module else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(c) = ci.as_ref().filter(|c| !c.p_code.is_null() && c.code_size >= 4) else { return f(dev.real, ci, alloc, out) };
        let code = std::slice::from_raw_parts(c.p_code, c.code_size / 4);
        let edited = if dev.phys().driver_id == vk::DriverId::ARM_PROPRIETARY { edit(code) } else { None };
        if edited.is_some() {
            once!(info, "spirv: Arm driver shader edits in use (bool spec-constant composites, clip/cull distance)");
        }
        let words: &[u32] = edited.as_deref().unwrap_or(code);
        if wlog::enabled(wlog::SHADER) {
            wlog::dump_shader(words);
        }
        match edited.as_ref() {
            Some(v) => {
                let mut n = *c;
                n.code_size = v.len() * 4;
                n.p_code = v.as_ptr();
                f(dev.real, &n, alloc, out)
            }
            None => f(dev.real, ci, alloc, out),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ins(op: u32, args: &[u32]) -> Vec<u32> {
        let mut v = vec![((args.len() as u32 + 1) << 16) | op];
        v.extend_from_slice(args);
        v
    }

    fn module(body: &[Vec<u32>]) -> Vec<u32> {
        let mut v = vec![MAGIC, 0x0001_0000, 0, 100, 0];
        for i in body {
            v.extend_from_slice(i);
        }
        v
    }

    #[test]
    fn bool_vector_of_spec_constants_becomes_spec_composite() {
        // %2 = bool, %3 = vec2 bool, %4 %5 spec constants, %6 = composite(%4 %5), %7 = composite(%4 %8)
        let mut m = module(&[
            ins(OP_TYPE_BOOL, &[2]),
            ins(OP_TYPE_VECTOR, &[3, 2, 2]),
            ins(OP_SPEC_CONSTANT_TRUE, &[2, 4]),
            ins(OP_SPEC_CONSTANT_FALSE, &[2, 5]),
            ins(OP_CONSTANT_COMPOSITE, &[3, 6, 4, 5]),
            ins(OP_CONSTANT_COMPOSITE, &[3, 7, 4, 8]),
        ]);
        let first = 5 + 2 + 4 + 3 + 3;
        assert_eq!(patch_bool_spec_composites(&mut m), 1);
        assert_eq!(m[first] & 0xFFFF, OP_SPEC_CONSTANT_COMPOSITE);
        assert_eq!(m[first] >> 16, 5, "word count kept");
        assert_eq!(m[first + 5] & 0xFFFF, OP_CONSTANT_COMPOSITE, "a non-spec constituent keeps it constant");
    }

    #[test]
    fn non_bool_composites_untouched() {
        // vec2 of int (%2 = int type is not OpTypeBool)
        let mut m = module(&[ins(21, &[2, 32, 1]), ins(OP_TYPE_VECTOR, &[3, 2, 2]), ins(OP_SPEC_CONSTANT, &[2, 4, 1]), ins(OP_CONSTANT_COMPOSITE, &[3, 6, 4, 4])]);
        assert_eq!(patch_bool_spec_composites(&mut m), 0);
    }

    #[test]
    fn clip_cull_removed() {
        let m = module(&[
            ins(OP_CAPABILITY, &[1]),
            ins(OP_CAPABILITY, &[CAP_CLIP]),
            ins(OP_CAPABILITY, &[CAP_CULL]),
            ins(OP_DECORATE, &[9, DECORATION_BUILTIN, BUILTIN_CLIP]),
            ins(OP_DECORATE, &[10, DECORATION_BUILTIN, 0]),
            ins(OP_DECORATE, &[11, DECORATION_BUILTIN, BUILTIN_CULL]),
            ins(OP_DECORATE, &[12, 30, 0]),
        ]);
        let out = remove_clip_cull(&m).unwrap();
        let expect = module(&[ins(OP_CAPABILITY, &[1]), ins(OP_DECORATE, &[10, DECORATION_BUILTIN, 0]), ins(OP_DECORATE, &[12, 30, 0])]);
        assert_eq!(out, expect);
        assert!(remove_clip_cull(&expect).is_none());
    }

    #[test]
    fn malformed_and_foreign_modules() {
        // A zero-length instruction stops the walk instead of looping or reading past the end.
        let mut m = module(&[vec![0], ins(OP_CAPABILITY, &[CAP_CLIP])]);
        assert_eq!(patch_bool_spec_composites(&mut m), 0);
        assert!(remove_clip_cull(&m).is_none());
        // Truncated: the length runs past the end.
        let t = vec![MAGIC, 0, 0, 1, 0, (9 << 16) | OP_CAPABILITY, CAP_CLIP];
        assert!(remove_clip_cull(&t).is_none());
        // Wrong magic: edit() leaves it alone.
        assert!(edit(&[0xdead_beef, 0, 0, 0, 0, (2 << 16) | OP_CAPABILITY, CAP_CLIP]).is_none());
    }
}
