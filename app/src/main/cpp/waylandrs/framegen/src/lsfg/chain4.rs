// SPDX-License-Identifier: GPL-3.0-or-later
//
// LSFG 4 compute graph for the Rust compositor.
//
// Ported from MAKO (https://github.com/eugeniosegala/MAKO, commit 118f9a7),
// engine/mako-backend/src/shaderchains/lsfg40.{hpp,cpp}, Copyright (C) 2025-2026 Eugenio Segala and
// contributors, by way of snoozeGG's LSFG4-Android (commit e8129d8, lsfg4/graph.{hpp,cpp}), whose
// shader table and densely numbered bindings match the DXVK translator this app uses (the same
// vendored DXVK 2.6.2 dxbc). Same images, formats, extents, wiring, dispatch sizes, batches and
// constants as theirs; references to their lines are to those two files. No Lossless Scaling code
// or shader is included: the SPIR-V comes from the cache the app builds from the user's own
// Lossless.dll.
//
// Differences, all in how the work is recorded, not in what runs:
// * Each prepass variant (full / history-only, per source parity) is recorded once into a
//   secondary command buffer and replayed every frame (MAKO also records once per phase and
//   reuses, mako.cpp:208-214); `BANNER_LSFG4_SECONDARY=0` records it into the frame instead.
// * Consecutive dispatches of the same pipeline in a batch bind it once.
// * The 32 pipelines live in `Pipelines` and survive chain rebuilds (resize, flow-scale step).
// * Generated-frame constants are per generation slot (count, index) like the 3.1 chain, instead
//   of rewriting one buffer per output (mako.cpp:1229-1245): no host write while frames are in
//   flight.

use ash::vk;

use super::cache::{LSFG4_FIRST, LSFG4_LAST};
use super::common::{generation_slot, slot_timestamp, Arena, Ctx, ImgId, Pass, Resources, Writer, GENERATION_SLOTS};
use crate::vkutil::{image_barrier, COLOR_RANGE};

const UBO: vk::DescriptorType = vk::DescriptorType::UNIFORM_BUFFER;
const SMP: vk::DescriptorType = vk::DescriptorType::SAMPLER;
const SAM: vk::DescriptorType = vk::DescriptorType::SAMPLED_IMAGE;
const STO: vk::DescriptorType = vk::DescriptorType::STORAGE_IMAGE;

pub const STAGES: usize = 32;
/// Generated-frame targets per slot (the ring holds at most 3).
pub const MAX_TARGETS: usize = 3;
pub const CONSTANTS_SIZE: usize = 32;

/// The interface of one LSFG 4 shader (LSFG4-Android graph.hpp:29-37, kSpecs graph.cpp:24-36).
/// Bindings are numbered densely in this order: uniform buffers, samplers (s0 = border, s1 =
/// clamping; `only_second_sampler`: the shader declares s1 alone), sampled images, storage images.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ShaderSpec {
    pub id: u32,
    pub sampled: u32,
    pub storage: u32,
    pub buffers: u32,
    pub samplers: u32,
    pub only_second_sampler: bool,
}

const fn sp(id: u32, sampled: u32, storage: u32, buffers: u32, samplers: u32, only_second_sampler: bool) -> ShaderSpec {
    ShaderSpec { id, sampled, storage, buffers, samplers, only_second_sampler }
}

pub const SPECS: [ShaderSpec; STAGES] = [
    sp(401, 1, 8, 1, 2, true),
    sp(402, 1, 3, 0, 2, true),
    sp(403, 4, 2, 0, 2, false),
    sp(404, 13, 1, 1, 2, false),
    sp(405, 9, 3, 0, 2, false),
    sp(406, 3, 4, 0, 1, false),
    sp(407, 4, 4, 0, 1, false),
    sp(408, 4, 4, 0, 1, false),
    sp(409, 4, 4, 0, 1, false),
    sp(410, 5, 1, 0, 2, false),
    sp(411, 9, 4, 0, 2, false),
    sp(412, 4, 4, 0, 1, false),
    sp(413, 4, 4, 0, 1, false),
    sp(414, 4, 4, 0, 1, false),
    sp(415, 5, 1, 0, 2, false),
    sp(416, 1, 2, 0, 1, false),
    sp(417, 2, 2, 0, 1, false),
    sp(418, 4, 2, 0, 1, false),
    sp(419, 2, 4, 0, 1, false),
    sp(420, 6, 4, 0, 1, false),
    sp(421, 4, 4, 0, 1, false),
    sp(422, 10, 2, 0, 2, false),
    sp(423, 2, 2, 0, 1, false),
    sp(424, 2, 2, 0, 1, false),
    sp(425, 2, 2, 0, 1, false),
    sp(426, 4, 2, 0, 2, false),
    sp(427, 4, 2, 0, 1, false),
    sp(428, 3, 2, 0, 1, false),
    sp(429, 2, 2, 0, 1, false),
    sp(430, 2, 2, 0, 1, false),
    sp(431, 2, 2, 0, 1, false),
    sp(432, 4, 4, 0, 2, true),
];

pub fn spec_of(id: u32) -> Option<&'static ShaderSpec> {
    if (LSFG4_FIRST..=LSFG4_LAST).contains(&id) {
        SPECS.get((id - LSFG4_FIRST) as usize)
    } else {
        None
    }
}

impl ShaderSpec {
    /// Descriptor runs in binding order.
    pub fn bindings(&self) -> [(u32, vk::DescriptorType); 4] {
        let samplers = if self.only_second_sampler { 1 } else { self.samplers };
        [(self.buffers, UBO), (samplers, SMP), (self.sampled, SAM), (self.storage, STO)]
    }
}

/// The descriptor types of a module's Binding decorations, in binding order, read from its SPIR-V
/// (set 0 only; the translator puts everything there). None for a malformed module.
pub fn module_bindings(words: &[u32]) -> Option<Vec<vk::DescriptorType>> {
    use std::collections::HashMap;
    const OP_TYPE_IMAGE: u32 = 25;
    const OP_TYPE_SAMPLER: u32 = 26;
    const OP_TYPE_STRUCT: u32 = 30;
    const OP_TYPE_POINTER: u32 = 32;
    const OP_VARIABLE: u32 = 59;
    const OP_DECORATE: u32 = 71;
    const OP_FUNCTION: u32 = 54;
    const DECORATION_BINDING: u32 = 33;
    if words.len() < 5 || words[0] != super::cache::SPIRV_MAGIC {
        return None;
    }
    let mut kind: HashMap<u32, vk::DescriptorType> = HashMap::new();
    let mut pointee: HashMap<u32, u32> = HashMap::new();
    let mut var_type: HashMap<u32, u32> = HashMap::new();
    let mut binding: Vec<(u32, u32)> = Vec::new();
    let mut i = 5;
    while i < words.len() {
        let n = (words[i] >> 16) as usize;
        let op = words[i] & 0xFFFF;
        if n == 0 || i + n > words.len() {
            return None;
        }
        match op {
            OP_FUNCTION => break,
            OP_TYPE_SAMPLER if n >= 2 => {
                kind.insert(words[i + 1], SMP);
            }
            OP_TYPE_IMAGE if n >= 8 => {
                kind.insert(words[i + 1], if words[i + 7] == 2 { STO } else { SAM });
            }
            OP_TYPE_STRUCT if n >= 2 => {
                kind.insert(words[i + 1], UBO);
            }
            OP_TYPE_POINTER if n == 4 => {
                pointee.insert(words[i + 1], words[i + 3]);
            }
            OP_VARIABLE if n >= 4 => {
                var_type.insert(words[i + 2], words[i + 1]);
            }
            OP_DECORATE if n == 4 && words[i + 2] == DECORATION_BINDING => binding.push((words[i + 3], words[i + 1])),
            _ => {}
        }
        i += n;
    }
    binding.sort_unstable();
    binding
        .iter()
        .map(|(_, var)| var_type.get(var).and_then(|t| pointee.get(t)).and_then(|t| kind.get(t)).copied())
        .collect()
}

/// A module of stage `id` declares exactly the bindings its shader table entry says, numbered
/// densely 0..n in the order the layout uses (the DXVK translator's encounter order).
pub fn check_bindings(id: u32, words: &[u32]) -> Result<(), String> {
    let spec = spec_of(id).ok_or_else(|| format!("{id} is not an LSFG 4 stage"))?;
    let want: Vec<vk::DescriptorType> = spec.bindings().iter().flat_map(|(n, ty)| std::iter::repeat_n(*ty, *n as usize)).collect();
    let got = module_bindings(words).ok_or_else(|| format!("shader {id} is not readable SPIR-V"))?;
    if got == want {
        Ok(())
    } else {
        Err(format!("shader {id} declares {} bindings that do not match the LSFG 4 table ({} expected)", got.len(), want.len()))
    }
}

/// LSFG 4's 32-byte constant buffer (MAKO lsfg40.hpp:23-32, LSFG4-Android graph.cpp:38-47):
/// int2 inputOffset, uint advancedColorKind, uint hdrSupport, float resolutionInvScale,
/// float timestamp, uint2 pad. `hdr` is the scRGB-linear model (MAKO usesHdrModel); this
/// compositor's FP16 frames carry PQ code values, which MAKO runs with it off.
pub fn constants_bytes(hdr: bool, inv_scale: f32, timestamp: f32) -> [u8; CONSTANTS_SIZE] {
    let mut b = [0u8; CONSTANTS_SIZE];
    b[8..12].copy_from_slice(&(if hdr { 2u32 } else { 0 }).to_le_bytes());
    b[12..16].copy_from_slice(&u32::from(hdr).to_le_bytes());
    b[16..20].copy_from_slice(&inv_scale.to_le_bytes());
    b[20..24].copy_from_slice(&timestamp.to_le_bytes());
    b
}

// ---- geometry (lsfg40.cpp:30-84, graph.cpp:49-79) --------------------------------------------

pub const MAX_LEVELS: u32 = 10;
/// MAKO's refined motion levels (lsfg40.cpp:34 defaultRefinedLevels), the most this graph runs.
pub const REFINED_LEVELS: u32 = 3;

pub const fn ceil_div(value: u32, divisor: u32) -> u32 {
    let v = value.div_ceil(divisor);
    if v < 1 {
        1
    } else {
        v
    }
}

/// Flow-scaled size at pyramid level `level`: ceil(flow / 2^level).
pub fn level_extent(flow: vk::Extent2D, level: u32) -> vk::Extent2D {
    vk::Extent2D { width: ceil_div(flow.width, 1 << level), height: ceil_div(flow.height, 1 << level) }
}

pub fn scaled_extent(flow: vk::Extent2D, scale: f32) -> vk::Extent2D {
    vk::Extent2D {
        width: ((flow.width as f32 * scale).ceil() as u32).max(1),
        height: ((flow.height as f32 * scale).ceil() as u32).max(1),
    }
}

pub fn groups(e: vk::Extent2D, x: u32, y: u32) -> (u32, u32) {
    (ceil_div(e.width, x), ceil_div(e.height, y))
}

/// The deepest level whose shorter side still spans two texels one level further down.
pub fn pyramid_levels(flow: vk::Extent2D) -> u32 {
    let shorter = flow.width.min(flow.height);
    let mut levels = MAX_LEVELS;
    while levels > 1 && ceil_div(shorter, 1 << (levels + 1)) < 2 {
        levels -= 1;
    }
    levels
}

/// The motion resolution: source / (1 / flow scale), as MAKO sizes it (mako.cpp:678-681, `flow`
/// being the inverse of the user's flow scale) and LSFG4-Android (graph.cpp:135-138).
pub fn flow_extent(source: vk::Extent2D, flow_scale: f32) -> vk::Extent2D {
    let inv = 1.0 / flow_scale;
    vk::Extent2D {
        width: ((source.width as f32 / inv) as u32).max(1),
        height: ((source.height as f32 / inv) as u32).max(1),
    }
}

/// Image format of a graph image: fixed, or the input's (the frame copies).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Fmt {
    Fixed(vk::Format),
    Source,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ImgSpec {
    pub extent: vk::Extent2D,
    pub fmt: Fmt,
}

/// What a descriptor points at: a graph image, the input copy of a parity, or the frame target.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ref {
    Img(usize),
    Input(usize),
    Target,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ubo {
    Prepass,
    Output,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PassSpec {
    pub stage: u32,
    pub sampled: Vec<Ref>,
    pub storage: Vec<Ref>,
    pub ubo: Option<Ubo>,
    pub groups: (u32, u32),
    /// This and the next `batch - 1` passes are independent (one barrier before them).
    pub batch: u32,
}

fn ps(stage: u32, sampled: Vec<Ref>, storage: Vec<Ref>, ubo: Option<Ubo>, groups: (u32, u32)) -> PassSpec {
    PassSpec { stage, sampled, storage, ubo, groups, batch: 1 }
}

/// The whole graph at one size: every image and every dispatch, before any Vulkan object.
#[derive(Clone, Debug)]
pub struct Graph {
    pub source: vk::Extent2D,
    pub flow: vk::Extent2D,
    pub levels: u32,
    pub refined: u32,
    pub images: Vec<ImgSpec>,
    /// Image preparation and motion for a real frame of parity p (it reads input p).
    pub prepass: [Vec<PassSpec>; 2],
    /// The first `history[p]` prepass entries make the next frame's history (frame copy, pyramid,
    /// features); a frame that generates nothing runs only them.
    pub history: [usize; 2],
    /// Synthesis of one generated frame after a real frame of parity p.
    pub output: [PassSpec; 2],
    /// The stand-in read for unbound inputs (never written; every image starts zeroed, MAKO
    /// initialize). The two sinks follow it.
    #[cfg_attr(not(test), allow(dead_code))]
    pub zero: usize,
}

fn range(v: &[usize], first: usize, n: usize) -> Vec<Ref> {
    v[first..first + n].iter().map(|i| Ref::Img(*i)).collect()
}

fn join(mut a: Vec<Ref>, b: Vec<Ref>) -> Vec<Ref> {
    a.extend(b);
    a
}

impl Graph {
    /// MAKO Lsfg40Graph::Lsfg40Graph (lsfg40.cpp:86-384) / LSFG4-Android Graph::Graph
    /// (graph.cpp:113-332), UI detection on (lsfg40.cpp:93-94). `refined`: refined motion levels
    /// ("motion detail", 1..3). MAKO always asks for 3 and gets min(3, levels); fewer only drops
    /// the 411-415 refinement of the coarser of those levels, which then read the zero stand-in
    /// exactly like every level from 3 down does with the default.
    ///
    /// MAKO runs each level's three pass groups (motion 405-410, refinement 411-415, blend
    /// 422-426) one after another because they share scratch images. `overlap` gives refinement
    /// and blend their own scratch and lets everything that does not depend on each other run
    /// together ([`overlap_batches`]): the same dispatches on the same inputs, fewer barriers.
    pub fn new(source: vk::Extent2D, flow_scale: f32, refined: u32, overlap: bool) -> Graph {
        let flow = flow_extent(source, flow_scale);
        let l_count = pyramid_levels(flow);
        let r_count = refined.clamp(1, REFINED_LEVELS).min(l_count);
        let rgba8 = Fmt::Fixed(vk::Format::R8G8B8A8_UNORM);
        let rg16f = Fmt::Fixed(vk::Format::R16G16_SFLOAT);
        let r16f = Fmt::Fixed(vk::Format::R16_SFLOAT);
        let r8 = Fmt::Fixed(vk::Format::R8_UNORM);
        let mut images: Vec<ImgSpec> = Vec::new();
        let mut make = |extent: vk::Extent2D, fmt: Fmt| {
            images.push(ImgSpec { extent, fmt });
            images.len() - 1
        };
        let lv = |l: u32| level_extent(flow, l);
        let l = l_count as usize;
        let r = r_count as usize;

        let frame_copies = [make(source, Fmt::Source), make(source, Fmt::Source)];
        let pyramid: Vec<usize> = (0..l_count).map(|i| make(lv(i), rgba8)).collect();
        // [parity][level][4]
        let features: Vec<Vec<Vec<usize>>> =
            (0..2).map(|_| (0..l_count).map(|i| (0..4).map(|_| make(lv(i + 2), rgba8)).collect()).collect()).collect();
        // [parity * 2 + k]
        let global: Vec<usize> = (0..4).map(|_| make(scaled_extent(flow, 0.5), rgba8)).collect();
        // Direction A and the features: levels 0..L+2, 6 images at 0 and 8 above (lsfg40.cpp:153-160).
        let scratch: Vec<Vec<usize>> =
            (0..l_count + 2).map(|u| (0..if u == 0 { 6 } else { 8 }).map(|_| make(lv(u + 1), rgba8)).collect()).collect();
        // Direction B, levels 1..L+2 (lsfg40.cpp:169-176); level 0 is never used.
        let scratch_b: Vec<Vec<usize>> =
            (0..l_count + 2).map(|u| if u == 0 { Vec::new() } else { (0..8).map(|_| make(lv(u + 1), rgba8)).collect() }).collect();
        // Feature level l writes eight images at level l+2 of its own (lsfg40.cpp:161-168).
        let feature_scratch: Vec<Vec<usize>> =
            (0..l_count).map(|i| (0..8).map(|_| make(lv(i + 2), rgba8)).collect()).collect();
        let mut levels = |n: u32, fmt: Fmt| -> Vec<usize> { (0..n).map(|i| make(lv(i + 2), fmt)).collect() };
        let motion_a = levels(l_count, rg16f);
        let motion_b = levels(l_count, rg16f);
        let refined_a = levels(r_count, rg16f);
        let refined_b = levels(r_count, rg16f);
        let blend_a0 = levels(l_count, r16f);
        let blend_a1 = levels(l_count, r16f);
        let blend_b0 = levels(l_count, r16f);
        let blend_b1 = levels(l_count, r16f);
        let tail0 = make(scaled_extent(flow, 0.25), r16f);
        let tail1 = make(scaled_extent(flow, 0.25), r16f);
        // UI detection works at half the flow size (lsfg40.cpp:105-108).
        let ui_mask = make(scaled_extent(flow, 0.5), r8);
        let ui_history = make(scaled_extent(flow, 0.5), r16f);
        // Stand-ins for inputs and outputs Lossless Scaling leaves unbound (lsfg40.cpp:109-116).
        let helper = level_extent(flow, 2.min(l_count));
        let zero = make(helper, rgba8);
        let sink = make(helper, rgba8);
        let sink_b = make(helper, rgba8);
        // [direction][level]: scratch of the refinement and blend groups when they overlap motion.
        let mut own = |levels: u32, n: usize| -> [Vec<Vec<usize>>; 2] {
            [0, 1].map(|_| {
                (0..levels).map(|u| (0..if u == 0 || !overlap { 0 } else { n }).map(|_| make(lv(u + 1), rgba8)).collect()).collect()
            })
        };
        let refine_scratch = own(r_count + 2, 8);
        let blend_scratch = own(l_count + 2, 4);

        let at = |imgs: &[usize], level: usize| Ref::Img(if level < imgs.len() { imgs[level] } else { zero });
        let motion_groups = |level: u32| groups(lv(level), 8, 4);

        let mut prepass: [Vec<PassSpec>; 2] = [Vec::new(), Vec::new()];
        let mut history = [0usize; 2];
        let mut output: Vec<PassSpec> = Vec::new();
        for p in 0..2usize {
            let q = 1 - p;
            let passes = &mut prepass[p];
            // 401: copy the frame and build pyramid levels 0-6.
            let mut outs = vec![Ref::Img(frame_copies[p])];
            for i in 0..7 {
                outs.push(Ref::Img(if i < l { pyramid[i] } else { sink }));
            }
            passes.push(ps(401, vec![Ref::Input(p)], outs, Some(Ubo::Prepass), groups(source, 64, 64)));
            // 402: continue the pyramid past level 6.
            if l > 7 {
                let deeper = (7..10).map(|i| Ref::Img(if i < l { pyramid[i] } else { sink })).collect();
                passes.push(ps(402, vec![Ref::Img(pyramid[6])], deeper, None, groups(flow, 512, 512)));
            }
            // Features per level; each step covers every level at once.
            let mut steps: [Vec<PassSpec>; 6] = Default::default();
            for i in 0..l {
                let lvl = l - 1 - i;
                let here = groups(lv(lvl as u32 + 1), 8, 8);
                let below = groups(lv(lvl as u32 + 2), 8, 8);
                let low = &feature_scratch[lvl];
                let edges = if lvl == 0 { range(&global, p * 2, 2) } else { range(&scratch[lvl], 4, 2) };
                steps[0].push(ps(416, vec![Ref::Img(pyramid[lvl])], range(&scratch[lvl], 0, 2), None, here));
                steps[1].push(ps(417, range(&scratch[lvl], 0, 2), range(&scratch[lvl], 2, 2), None, here));
                steps[2].push(ps(418, range(&scratch[lvl], 0, 4), edges.clone(), None, here));
                steps[3].push(ps(419, edges.clone(), range(low, 0, 4), None, below));
                steps[4].push(ps(420, join(edges, range(low, 0, 4)), range(low, 4, 4), None, below));
                steps[5].push(ps(421, range(low, 4, 4), range(&features[p][lvl], 0, 4), None, below));
            }
            for mut step in steps {
                if let Some(first) = step.first_mut() {
                    first.batch = l as u32;
                }
                passes.append(&mut step);
            }
            history[p] = passes.len();

            // 427-431: UI detection at half and quarter flow resolution.
            let half = groups(scaled_extent(flow, 0.5), 8, 8);
            let quarter = groups(scaled_extent(flow, 0.25), 8, 8);
            let ui = [
                ps(427, join(range(&global, q * 2, 2), range(&global, p * 2, 2)), range(&scratch[0], 0, 2), None, half),
                ps(428, join(range(&scratch[0], 0, 2), vec![Ref::Img(ui_history)]), range(&scratch[1], 2, 2), None, quarter),
                ps(429, range(&scratch[1], 2, 2), range(&scratch[1], 0, 2), None, quarter),
                ps(430, range(&scratch[1], 0, 2), range(&scratch[1], 2, 2), None, quarter),
                ps(431, range(&scratch[1], 2, 2), vec![Ref::Img(ui_mask), Ref::Img(ui_history)], None, half),
            ];

            // 405-415, 422-426, 432: motion in both directions, coarse to fine.
            for i in 0..l {
                let lvl = l - 1 - i;
                let direction = |forward: bool| -> Vec<PassSpec> {
                    let set = if forward { &scratch } else { &scratch_b };
                    let none = Ref::Img(if forward { sink } else { sink_b });
                    let motion = if forward { &motion_a } else { &motion_b };
                    let refined = if forward { &refined_a } else { &refined_b };
                    let blend0 = if forward { &blend_a0 } else { &blend_b0 };
                    let blend1 = if forward { &blend_a1 } else { &blend_b1 };
                    let up = &set[lvl + 1];
                    let down = &set[lvl + 2];
                    let prev = range(&features[q][lvl], 0, 4);
                    let cur = range(&features[p][lvl], 0, 4);
                    let ordered = if forward { join(prev, cur) } else { join(cur, prev) };
                    let g2 = motion_groups(lvl as u32 + 2);
                    let g3 = motion_groups(lvl as u32 + 3);
                    let mut out = vec![
                        ps(405, join(ordered.clone(), vec![at(motion, lvl + 1)]), range(up, 0, 3), None, g2),
                        ps(406, range(up, 0, 3), range(down, 0, 4), None, g3),
                        ps(407, range(down, 0, 4), range(down, 4, 4), None, g3),
                        ps(408, range(down, 4, 4), range(down, 0, 4), None, g3),
                        ps(409, range(down, 0, 4), range(down, 4, 4), None, g3),
                        ps(432, range(down, 4, 4), range(up, 0, 4), None, g2),
                        ps(410, join(range(up, 0, 4), vec![at(motion, lvl + 1)]), vec![Ref::Img(motion[lvl])], None, g2),
                    ];
                    let d = usize::from(!forward);
                    if lvl < r {
                        let (up, down) =
                            if overlap { (&refine_scratch[d][lvl + 1], &refine_scratch[d][lvl + 2]) } else { (up, down) };
                        out.push(ps(411, join(ordered.clone(), vec![at(refined, lvl + 1)]), range(up, 0, 4), None, g2));
                        out.push(ps(412, range(up, 0, 4), range(down, 0, 4), None, g3));
                        out.push(ps(413, range(down, 0, 4), range(down, 4, 4), None, g3));
                        out.push(ps(414, range(down, 4, 4), range(down, 0, 4), None, g3));
                        out.push(ps(432, range(down, 0, 4), range(up, 0, 4), None, g2));
                        out.push(ps(415, join(range(up, 0, 4), vec![at(refined, lvl + 1)]), vec![Ref::Img(refined[lvl])], None, g2));
                    }
                    let (up, down) = if overlap { (&blend_scratch[d][lvl + 1], &blend_scratch[d][lvl + 2]) } else { (up, down) };
                    out.push(ps(422, join(ordered, vec![Ref::Img(motion[lvl]), at(refined, lvl)]), range(up, 0, 2), None, g2));
                    out.push(ps(423, range(up, 0, 2), range(down, 0, 2), None, g3));
                    out.push(ps(424, range(down, 0, 2), range(down, 2, 2), None, g3));
                    out.push(ps(425, range(down, 2, 2), range(down, 0, 2), None, g3));
                    // Lossless Scaling leaves this pass's second pair unbound (lsfg40.cpp:344-347).
                    out.push(ps(432, join(range(down, 0, 2), vec![Ref::Img(zero), Ref::Img(zero)]), join(range(up, 0, 2), vec![none, none]), None, g2));
                    out.push(ps(
                        426,
                        join(range(up, 0, 2), vec![at(blend0, lvl + 1), at(blend1, lvl + 1)]),
                        vec![Ref::Img(blend0[lvl]), Ref::Img(blend1[lvl])],
                        None,
                        g2,
                    ));
                    out
                };
                let forward = direction(true);
                let backward = direction(false);
                let overlap_ui = i == 0 && l >= 2;
                if i == 0 && !overlap_ui {
                    passes.extend(ui.iter().cloned());
                }
                for (k, (f, b)) in forward.into_iter().zip(backward).enumerate() {
                    let with_ui = overlap_ui && k < ui.len();
                    let mut f = f;
                    f.batch = if with_ui { 3 } else { 2 };
                    passes.push(f);
                    passes.push(b);
                    if with_ui {
                        passes.push(ui[k].clone());
                    }
                }
            }

            // 403: occlusion.
            passes.push(ps(
                403,
                vec![Ref::Img(refined_a[0]), Ref::Img(refined_b[0]), Ref::Img(blend_a1[0]), Ref::Img(blend_b1[0])],
                vec![Ref::Img(tail0), Ref::Img(tail1)],
                None,
                groups(source, 64, 64),
            ));
            if overlap {
                overlap_batches(passes, history[p], &[sink, sink_b]);
            }

            // 404: synthesis, once per generated frame.
            output.push(ps(
                404,
                vec![
                    Ref::Img(frame_copies[q]),
                    Ref::Img(frame_copies[p]),
                    Ref::Img(motion_a[0]),
                    Ref::Img(motion_b[0]),
                    Ref::Img(refined_a[0]),
                    Ref::Img(refined_b[0]),
                    Ref::Img(blend_a0[0]),
                    Ref::Img(blend_b0[0]),
                    Ref::Img(blend_a1[0]),
                    Ref::Img(blend_b1[0]),
                    Ref::Img(tail0),
                    Ref::Img(tail1),
                    Ref::Img(ui_mask),
                ],
                vec![Ref::Target],
                Some(Ubo::Output),
                groups(source, 16, 16),
            ));
        }
        let output1 = output.pop().unwrap_or_else(|| ps(404, Vec::new(), Vec::new(), None, (1, 1)));
        let output0 = output.pop().unwrap_or_else(|| ps(404, Vec::new(), Vec::new(), None, (1, 1)));
        Graph { source, flow, levels: l_count, refined: r_count, images, prepass, history, output: [output0, output1], zero }
    }

    /// Every pass is wired the way its shader declares (LSFG4-Android graph.cpp:342-344).
    pub fn wiring_ok(&self) -> bool {
        self.prepass.iter().flatten().chain(self.output.iter()).all(|p| {
            spec_of(p.stage).is_some_and(|s| {
                p.sampled.len() == s.sampled as usize && p.storage.len() == s.storage as usize && p.ubo.is_some() == (s.buffers == 1)
            })
        })
    }

    /// Descriptor sets and descriptors per type for both parities' prepass plus `output_sets`
    /// 404 sets.
    pub fn descriptor_counts(&self, output_sets: u32) -> (u32, [u32; 4]) {
        let mut sets = 0u32;
        let mut n = [0u32; 4];
        let mut add = |stage: u32, times: u32| {
            if let Some(s) = spec_of(stage) {
                sets += times;
                for (i, (count, _)) in s.bindings().iter().enumerate() {
                    n[i] += count * times;
                }
            }
        };
        for p in self.prepass.iter().flatten() {
            add(p.stage, 1);
        }
        add(404, output_sets);
        (sets, n)
    }
}

/// Reorder `passes[from..]` into the fewest batches that keep every dependency: a pass goes in the
/// first batch after the last earlier pass it conflicts with (it reads what that one writes, writes
/// what that one reads, or writes the same image). `sinks` are written by several passes and never
/// read, so they order nothing.
fn overlap_batches(passes: &mut Vec<PassSpec>, from: usize, sinks: &[usize]) {
    use std::collections::HashMap;
    let img = |r: &Ref| if let Ref::Img(i) = r { Some(*i) } else { None };
    let tail = passes.split_off(from.min(passes.len()));
    // Per image: the first batch after its last write, and after its last read.
    let mut after_write: HashMap<usize, usize> = HashMap::new();
    let mut after_read: HashMap<usize, usize> = HashMap::new();
    let mut batches: Vec<Vec<PassSpec>> = Vec::new();
    for pass in tail {
        let reads: Vec<usize> = pass.sampled.iter().filter_map(img).collect();
        let writes: Vec<usize> = pass.storage.iter().filter_map(img).filter(|w| !sinks.contains(w)).collect();
        let at = |m: &HashMap<usize, usize>, i: &usize| m.get(i).copied().unwrap_or(0);
        let b = reads
            .iter()
            .map(|i| at(&after_write, i))
            .chain(writes.iter().map(|i| at(&after_write, i).max(at(&after_read, i))))
            .max()
            .unwrap_or(0);
        for i in &reads {
            let e = after_read.entry(*i).or_insert(0);
            *e = (*e).max(b + 1);
        }
        for i in &writes {
            after_write.insert(*i, b + 1);
        }
        if batches.len() <= b {
            batches.resize_with(b + 1, Vec::new);
        }
        batches[b].push(pass);
    }
    for mut batch in batches {
        let n = batch.len() as u32;
        for x in batch.iter_mut() {
            x.batch = 1;
        }
        if let Some(first) = batch.first_mut() {
            first.batch = n;
        }
        passes.append(&mut batch);
    }
}

// ---- barriers ------------------------------------------------------------------------------

/// What runs before a batch of independent passes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Bar {
    /// Nothing the batch touches was used since the last barrier.
    None,
    /// Only write-after-read hazards: an execution dependency, no cache work.
    Exec,
    /// Images written earlier that the batch reads (`true`) or writes again (`false`).
    Images(Vec<(usize, bool)>),
}

/// Precise barriers for the prepass of parity `p`: one entry per pass (meaningful at batch
/// starts), and the images 404 reads that are still unflushed at the end of the full prepass. Starts
/// after a full memory barrier (the prepass opens with one: the previous frame touched everything),
/// tracks which graph images were written / read since they were last covered, and asks only for
/// the dependencies the next batch needs, as the 3.1 chain's per-image barriers do. The input copy
/// carries its own transfer -> compute barrier and is not tracked.
pub fn plan_barriers(g: &Graph, p: usize) -> (Vec<Bar>, Vec<usize>) {
    use std::collections::BTreeSet;
    let passes = &g.prepass[p];
    let mut plan = vec![Bar::None; passes.len()];
    let mut written: BTreeSet<usize> = BTreeSet::new();
    let mut read: BTreeSet<usize> = BTreeSet::new();
    let img = |r: &Ref| if let Ref::Img(i) = r { Some(*i) } else { None };
    let mut i = 0;
    while i < passes.len() {
        let n = (passes[i].batch.max(1) as usize).min(passes.len() - i);
        let batch = &passes[i..i + n];
        let mut raw: BTreeSet<usize> = BTreeSet::new();
        let mut waw: BTreeSet<usize> = BTreeSet::new();
        let mut war = false;
        for x in batch {
            for r in x.sampled.iter().filter_map(img) {
                if written.contains(&r) {
                    raw.insert(r);
                }
            }
            for w in x.storage.iter().filter_map(img) {
                if written.contains(&w) {
                    waw.insert(w);
                } else if read.contains(&w) {
                    war = true;
                }
            }
        }
        // A write the batch reads and writes again only needs the read side flushed.
        waw.retain(|w| !raw.contains(w));
        if i > 0 {
            if !raw.is_empty() || !waw.is_empty() {
                let mut list: Vec<(usize, bool)> = raw.iter().map(|r| (*r, true)).collect();
                list.extend(waw.iter().map(|w| (*w, false)));
                for (x, _) in &list {
                    written.remove(x);
                }
                read.clear();
                plan[i] = Bar::Images(list);
            } else if war {
                read.clear();
                plan[i] = Bar::Exec;
            }
        }
        for x in batch {
            read.extend(x.sampled.iter().filter_map(img));
            written.extend(x.storage.iter().filter_map(img));
        }
        i += n;
    }
    let out: Vec<usize> = g.output[p].sampled.iter().filter_map(img).filter(|r| written.contains(r)).collect();
    (plan, out)
}

// ---- pipelines -----------------------------------------------------------------------------

/// SPIR-V of the 32 stages: full precision, and half precision where the cache has it.
pub struct Words<'a> {
    pub fp32: &'a [(u32, Vec<u32>)],
    pub fp16: &'a [(u32, Vec<u32>)],
    /// Only these stages may run half precision (None = all that have a half-precision module).
    pub fp16_only: Option<&'a [u32]>,
}

/// The 32 compute pipelines (one per stage; the graph's passes share them).
pub struct Pipelines {
    passes: Vec<Pass>,
    /// Stages that run their half-precision shader.
    pub half: u32,
    /// Half-precision stages whose pipeline the driver refused (they run full precision).
    pub refused: u32,
}

fn module(ctx: &Ctx, words: &[u32]) -> Option<vk::ShaderModule> {
    let ci = vk::ShaderModuleCreateInfo::default().code(words);
    // SAFETY: valid device; `words` is a complete SPIR-V module from the cache.
    unsafe { ctx.dev.create_shader_module(&ci, None) }.ok()
}

impl Pipelines {
    /// `fp16`: use the half-precision module of a stage when there is one. A refused
    /// half-precision pipeline falls back to the stage's full-precision module. Every module's
    /// bindings are checked against the table first. Err: why LSFG 4 cannot run.
    pub fn new(ctx: &Ctx, words: &Words<'_>, fp16: bool) -> Result<Pipelines, String> {
        let mut p = Pipelines { passes: Vec::with_capacity(STAGES), half: 0, refused: 0 };
        for spec in &SPECS {
            let full = words.fp32.iter().find(|(id, _)| *id == spec.id).map(|(_, w)| w.as_slice());
            let Some(full) = full else {
                p.destroy(ctx);
                return Err(format!("shader {} is missing", spec.id));
            };
            if let Err(e) = check_bindings(spec.id, full) {
                p.destroy(ctx);
                return Err(e);
            }
            let allowed = fp16 && words.fp16_only.is_none_or(|ids| ids.contains(&spec.id));
            let half = if allowed { words.fp16.iter().find(|(id, _)| *id == spec.id).map(|(_, w)| w.as_slice()) } else { None };
            let half = half.filter(|h| check_bindings(spec.id, h).is_ok());
            let bindings = spec.bindings();
            let mut made = None;
            if let Some(h) = half {
                if let Some(m) = module(ctx, h) {
                    made = Pass::with_module(ctx, m, &bindings);
                    // SAFETY: the pipeline (if any) keeps what it needs; the module is ours.
                    unsafe { ctx.dev.destroy_shader_module(m, None) };
                }
                if made.is_some() {
                    p.half += 1;
                } else {
                    p.refused += 1;
                }
            }
            if made.is_none() {
                if let Some(m) = module(ctx, full) {
                    made = Pass::with_module(ctx, m, &bindings);
                    // SAFETY: as above.
                    unsafe { ctx.dev.destroy_shader_module(m, None) };
                }
            }
            match made {
                Some(pass) => p.passes.push(pass),
                None => {
                    p.destroy(ctx);
                    return Err(format!("the driver refused the pipeline of shader {}", spec.id));
                }
            }
        }
        Ok(p)
    }

    fn pass(&self, stage: u32) -> Option<&Pass> {
        self.passes.get(stage.checked_sub(LSFG4_FIRST)? as usize)
    }

    pub fn destroy(&mut self, ctx: &Ctx) {
        for pass in self.passes.iter_mut() {
            pass.destroy(&ctx.dev);
        }
        self.passes.clear();
    }
}

// ---- chain ---------------------------------------------------------------------------------

#[derive(Clone, Copy, Default)]
struct Target {
    set: vk::DescriptorSet,
    view: vk::ImageView,
}

/// How a chain is built: the user's flow scale and motion detail, and the recording switches.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Opts {
    pub flow_scale: f32,
    /// Refined motion levels 1..3 (MAKO default 3).
    pub refined: u32,
    /// Record the prepass once into secondary command buffers (else every frame).
    pub secondary: bool,
    /// Per-batch barriers from [`plan_barriers`] (else one full memory barrier per batch).
    pub precise_barriers: bool,
    /// Run independent pass groups together (see [`Graph::new`]); false = MAKO's order.
    pub overlap: bool,
}

/// A batch's barrier with its image barriers made at build time (no per-frame allocation).
enum BuiltBar {
    None,
    Exec,
    Global,
    Images(Vec<vk::ImageMemoryBarrier<'static>>),
}

/// Recorded prepass replays: [parity][0 = full, 1 = history only].
struct Recorded {
    pool: vk::CommandPool,
    cmds: [[vk::CommandBuffer; 2]; 2],
}

/// The LSFG 4 graph at one size. Dropping it frees every object it made; the owner makes the
/// device idle first. The pipelines are the caller's (`Pipelines`), shared across rebuilds.
pub struct Chain4 {
    ctx: Ctx,
    graph: Graph,
    arena: Arena,
    res: Resources,
    pool: vk::DescriptorPool,
    imgs: Vec<ImgId>,
    inputs: [ImgId; 2],
    prepass_sets: [Vec<vk::DescriptorSet>; 2],
    targets: [[[Target; MAX_TARGETS]; GENERATION_SLOTS]; 2],
    out_buffers: [vk::Buffer; GENERATION_SLOTS],
    border: vk::Sampler,
    clamp: vk::Sampler,
    recorded: Option<Recorded>,
    initialized: bool,
    output_barrier: bool,
    last_pipeline: vk::Pipeline,
    /// [parity][pass]: what runs before the batch starting at that pass.
    bars: [Vec<BuiltBar>; 2],
    /// [parity]: before the first 404 of a frame.
    out_bars: [BuiltBar; 2],
    precise: bool,
}

fn barrier_exec(dev: &ash::Device, cmd: vk::CommandBuffer) {
    // SAFETY: `cmd` is recording.
    unsafe {
        dev.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[],
        )
    };
}

fn barrier_images(dev: &ash::Device, cmd: vk::CommandBuffer, list: &[vk::ImageMemoryBarrier<'static>]) {
    // SAFETY: `cmd` is recording; every image is the chain's and lives in GENERAL.
    unsafe {
        dev.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            list,
        )
    };
}

fn barrier_all(dev: &ash::Device, cmd: vk::CommandBuffer) {
    // Every image stays in GENERAL, so one memory barrier covers a whole batch
    // (LSFG4-Android graph.cpp:409-418).
    let mb = vk::MemoryBarrier::default()
        .src_access_mask(vk::AccessFlags::SHADER_WRITE)
        .dst_access_mask(vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE);
    // SAFETY: `cmd` is recording.
    unsafe {
        dev.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::DependencyFlags::empty(),
            &[mb],
            &[],
            &[],
        )
    };
}

impl Chain4 {
    /// Build every image, descriptor set and recorded prepass for `source` at `flow_scale`;
    /// `format` is the input's. None when any object could not be made.
    pub fn new(ctx: Ctx, pipes: &Pipelines, source: vk::Extent2D, format: vk::Format, opts: Opts) -> Option<Chain4> {
        let graph = Graph::new(source, opts.flow_scale, opts.refined, opts.overlap);
        if !graph.wiring_ok() {
            return None;
        }
        let mut c = Chain4 {
            ctx,
            graph,
            arena: Arena::default(),
            res: Resources::new(opts.flow_scale),
            pool: vk::DescriptorPool::null(),
            imgs: Vec::new(),
            inputs: [0; 2],
            prepass_sets: [Vec::new(), Vec::new()],
            targets: [[[Target::default(); MAX_TARGETS]; GENERATION_SLOTS]; 2],
            out_buffers: [vk::Buffer::null(); GENERATION_SLOTS],
            border: vk::Sampler::null(),
            clamp: vk::Sampler::null(),
            recorded: None,
            initialized: false,
            output_barrier: false,
            last_pipeline: vk::Pipeline::null(),
            bars: [Vec::new(), Vec::new()],
            out_bars: [BuiltBar::Global, BuiltBar::Global],
            precise: opts.precise_barriers,
        };
        c.build(pipes, format, opts.flow_scale, opts.secondary)?;
        Some(c)
    }

    fn view_of(&self, r: Ref) -> vk::ImageView {
        match r {
            Ref::Img(i) => self.imgs.get(i).map_or(vk::ImageView::null(), |id| self.arena.view(*id)),
            Ref::Input(p) => self.arena.view(self.inputs[p]),
            Ref::Target => vk::ImageView::null(),
        }
    }

    fn write_set(&self, set: vk::DescriptorSet, pass: &PassSpec, ubo: vk::Buffer, target: vk::ImageView) {
        let Some(spec) = spec_of(pass.stage) else { return };
        let mut w = Writer::new(set);
        if pass.ubo.is_some() {
            w = w.ubo(ubo, CONSTANTS_SIZE as u64);
        }
        // Register s0 is the border sampler, s1 the clamping one (graph.cpp:334-338, 363-364).
        if !spec.only_second_sampler {
            w = w.sampler(self.border);
        }
        if spec.samplers > 1 {
            w = w.sampler(self.clamp);
        }
        for r in &pass.sampled {
            w = w.sampled(self.view_of(*r));
        }
        for r in &pass.storage {
            w = w.storage(if *r == Ref::Target { target } else { self.view_of(*r) });
        }
        w.build(&self.ctx.dev);
    }

    fn build(&mut self, pipes: &Pipelines, format: vk::Format, flow_scale: f32, secondary: bool) -> Option<()> {
        let ctx = self.ctx.clone();
        for spec in self.graph.images.clone() {
            let f = match spec.fmt {
                Fmt::Fixed(f) => f,
                Fmt::Source => format,
            };
            let id = self.arena.create(&ctx, spec.extent, f)?;
            self.imgs.push(id);
        }
        for i in 0..2 {
            self.inputs[i] = self.arena.create(&ctx, self.graph.source, format)?;
        }

        let output_sets = (2 * GENERATION_SLOTS * MAX_TARGETS) as u32;
        let (sets, n) = self.graph.descriptor_counts(output_sets);
        let sizes: Vec<vk::DescriptorPoolSize> = [UBO, SMP, SAM, STO]
            .iter()
            .zip(n)
            .filter(|(_, c)| *c > 0)
            .map(|(ty, c)| vk::DescriptorPoolSize { ty: *ty, descriptor_count: c })
            .collect();
        let pci = vk::DescriptorPoolCreateInfo::default().max_sets(sets).pool_sizes(&sizes);
        // SAFETY: valid device and create info.
        self.pool = unsafe { ctx.dev.create_descriptor_pool(&pci, None) }.ok()?;

        self.border = self.res.sampler_default(&ctx);
        self.clamp = self.res.sampler(&ctx, vk::SamplerAddressMode::CLAMP_TO_EDGE, vk::CompareOp::ALWAYS, false);
        let inv = 1.0 / flow_scale;
        let prepass_ubo = self.res.raw_buffer(&ctx, 0x40_0000, &constants_bytes(false, inv, 0.5));
        if prepass_ubo == vk::Buffer::null() {
            return None;
        }
        for slot in 0..GENERATION_SLOTS {
            let ts = slot_timestamp(slot);
            self.out_buffers[slot] = self.res.raw_buffer(&ctx, 0x40_0001 + slot as u64, &constants_bytes(false, inv, ts));
            if self.out_buffers[slot] == vk::Buffer::null() {
                return None;
            }
        }

        for p in 0..2 {
            let layouts: Vec<vk::DescriptorSetLayout> =
                self.graph.prepass[p].iter().map(|s| pipes.pass(s.stage).map(|x| x.set_layout)).collect::<Option<_>>()?;
            let sets = alloc(&ctx, self.pool, &layouts)?;
            for (set, pass) in sets.iter().zip(self.graph.prepass[p].iter()) {
                self.write_set(*set, pass, prepass_ubo, vk::ImageView::null());
            }
            self.prepass_sets[p] = sets;
            let out_layout = pipes.pass(404)?.set_layout;
            let sets = alloc(&ctx, self.pool, &[out_layout; GENERATION_SLOTS * MAX_TARGETS])?;
            let mut k = 0;
            for slot in 0..GENERATION_SLOTS {
                for t in 0..MAX_TARGETS {
                    self.targets[p][slot][t] = Target { set: sets[k], view: vk::ImageView::null() };
                    k += 1;
                }
            }
        }

        self.build_barriers();
        if secondary {
            // A failure here only costs the replay: the prepass is then recorded every frame.
            self.recorded = self.record_secondaries(pipes);
        }
        Some(())
    }

    fn image_bar(&self, i: usize, read_next: bool) -> Option<vk::ImageMemoryBarrier<'static>> {
        let img = self.imgs.get(i).and_then(|id| self.arena.get(*id))?.image;
        let dst = if read_next { vk::AccessFlags::SHADER_READ } else { vk::AccessFlags::SHADER_WRITE };
        Some(image_barrier(img, vk::AccessFlags::SHADER_WRITE, dst, vk::ImageLayout::GENERAL, vk::ImageLayout::GENERAL))
    }

    /// The barrier before every batch: precise ([`plan_barriers`]) or one full memory barrier.
    /// Either way the prepass opens with a full one.
    fn build_barriers(&mut self) {
        for p in 0..2 {
            let n = self.graph.prepass[p].len();
            if !self.precise {
                self.bars[p] = (0..n).map(|_| BuiltBar::Global).collect();
                self.out_bars[p] = BuiltBar::Global;
                continue;
            }
            let (plan, out) = plan_barriers(&self.graph, p);
            let mut bars = Vec::with_capacity(n);
            for (k, b) in plan.iter().enumerate() {
                bars.push(match b {
                    _ if k == 0 => BuiltBar::Global,
                    Bar::None => BuiltBar::None,
                    Bar::Exec => BuiltBar::Exec,
                    Bar::Images(list) => BuiltBar::Images(list.iter().filter_map(|(i, r)| self.image_bar(*i, *r)).collect()),
                });
            }
            self.bars[p] = bars;
            self.out_bars[p] = if out.is_empty() {
                BuiltBar::None
            } else {
                BuiltBar::Images(out.iter().filter_map(|i| self.image_bar(*i, true)).collect())
            };
        }
    }

    /// Barrier commands per frame (full prepass) and how many are full memory barriers.
    pub fn barrier_counts(&self) -> (usize, usize) {
        let mut cmds = 0;
        let mut global = 0;
        let mut i = 0;
        let passes = &self.graph.prepass[0];
        while i < passes.len() {
            match self.bars[0].get(i) {
                Some(BuiltBar::None) => {}
                Some(BuiltBar::Global) => {
                    cmds += 1;
                    global += 1;
                }
                Some(_) => cmds += 1,
                None => {}
            }
            i += passes[i].batch.max(1) as usize;
        }
        match self.out_bars[0] {
            BuiltBar::None => {}
            BuiltBar::Global => {
                cmds += 1;
                global += 1;
            }
            _ => cmds += 1,
        }
        (cmds, global)
    }

    fn record_secondaries(&mut self, pipes: &Pipelines) -> Option<Recorded> {
        let dev = self.ctx.dev.clone();
        let pci = vk::CommandPoolCreateInfo::default().queue_family_index(self.ctx.queue_family);
        // SAFETY: valid device and create info.
        let pool = unsafe { dev.create_command_pool(&pci, None) }.ok()?;
        let ai = vk::CommandBufferAllocateInfo::default().command_pool(pool).level(vk::CommandBufferLevel::SECONDARY).command_buffer_count(4);
        // SAFETY: valid pool.
        let Ok(bufs) = (unsafe { dev.allocate_command_buffers(&ai) }) else {
            // SAFETY: pool created above, nothing allocated from it.
            unsafe { dev.destroy_command_pool(pool, None) };
            return None;
        };
        let rec = Recorded { pool, cmds: [[bufs[0], bufs[1]], [bufs[2], bufs[3]]] };
        let inherit = vk::CommandBufferInheritanceInfo::default();
        // Two frames of the same parity can be pending at once (frame N still on the GPU while
        // N+2 is submitted), hence SIMULTANEOUS_USE.
        let bi = vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::SIMULTANEOUS_USE).inheritance_info(&inherit);
        for p in 0..2 {
            for (v, len) in [self.graph.prepass[p].len(), self.graph.history[p]].into_iter().enumerate() {
                let cmd = rec.cmds[p][v];
                // SAFETY: freshly allocated secondary command buffer.
                let ok = unsafe { dev.begin_command_buffer(cmd, &bi) }.is_ok();
                if ok {
                    self.last_pipeline = vk::Pipeline::null();
                    self.record_passes(&dev, cmd, pipes, p, len);
                }
                // SAFETY: recording ended on the buffer begun above.
                if !ok || unsafe { dev.end_command_buffer(cmd) }.is_err() {
                    // SAFETY: nothing recorded here was submitted.
                    unsafe { dev.destroy_command_pool(rec.pool, None) };
                    return None;
                }
            }
        }
        Some(rec)
    }

    fn bind(&mut self, dev: &ash::Device, cmd: vk::CommandBuffer, pass: &Pass, set: vk::DescriptorSet) {
        if pass.pipeline() != self.last_pipeline {
            pass.bind_pipeline(dev, cmd);
            self.last_pipeline = pass.pipeline();
        }
        pass.bind_set(dev, cmd, set);
    }

    /// The first `len` passes of parity `p`, with each batch's barrier.
    fn record_passes(&mut self, dev: &ash::Device, cmd: vk::CommandBuffer, pipes: &Pipelines, p: usize, len: usize) {
        let mut i = 0;
        while i < len {
            let n = (self.graph.prepass[p][i].batch.max(1) as usize).min(len - i);
            match self.bars[p].get(i) {
                Some(BuiltBar::None) => {}
                Some(BuiltBar::Exec) => barrier_exec(dev, cmd),
                Some(BuiltBar::Images(list)) => barrier_images(dev, cmd, list),
                Some(BuiltBar::Global) | None => barrier_all(dev, cmd),
            }
            for k in i..i + n {
                let (stage, (gx, gy)) = {
                    let s = &self.graph.prepass[p][k];
                    (s.stage, s.groups)
                };
                let Some(pass) = pipes.pass(stage) else { continue };
                let set = self.prepass_sets[p][k];
                self.bind(dev, cmd, pass, set);
                // SAFETY: `cmd` is recording with this pass's pipeline and set bound.
                unsafe { dev.cmd_dispatch(cmd, gx, gy, 1) };
            }
            i += n;
        }
    }

    /// Zero every graph image and leave it in GENERAL (MAKO initialize, lsfg40.cpp:431-483).
    fn initialize(&mut self, cmd: vk::CommandBuffer) {
        let dev = self.ctx.dev.clone();
        let images: Vec<vk::Image> = self.imgs.iter().filter_map(|id| self.arena.get(*id).map(|i| i.image)).collect();
        let to_transfer: Vec<_> = images
            .iter()
            .map(|img| image_barrier(*img, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_WRITE, vk::ImageLayout::UNDEFINED, vk::ImageLayout::GENERAL))
            .collect();
        let to_compute: Vec<_> = images
            .iter()
            .map(|img| {
                image_barrier(
                    *img,
                    vk::AccessFlags::TRANSFER_WRITE,
                    vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE,
                    vk::ImageLayout::GENERAL,
                    vk::ImageLayout::GENERAL,
                )
            })
            .collect();
        let clear = vk::ClearColorValue::default();
        // SAFETY: `cmd` is recording; every image belongs to this chain.
        unsafe {
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TOP_OF_PIPE, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &to_transfer);
            for img in &images {
                dev.cmd_clear_color_image(cmd, *img, vk::ImageLayout::GENERAL, &clear, &[COLOR_RANGE]);
            }
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::COMPUTE_SHADER, vk::DependencyFlags::empty(), &[], &[], &to_compute);
        }
        for id in self.imgs.clone() {
            self.arena.set_layout(id, vk::ImageLayout::GENERAL);
        }
        self.initialized = true;
    }

    /// The input copy of frame `fc`'s parity (the caller copies the composed frame into it).
    pub fn input(&self, fc: u64) -> Option<(ImgId, vk::Image, vk::ImageLayout)> {
        let id = self.inputs[(fc % 2) as usize];
        self.arena.get(id).map(|i| (id, i.image, i.layout))
    }
    pub fn set_input_layout(&mut self, id: ImgId, layout: vk::ImageLayout) {
        self.arena.set_layout(id, layout);
    }

    /// Image preparation and motion for frame `fc` (input copied just before); `history_only`:
    /// only the part the next frame needs (frame copy, pyramid, features).
    pub fn dispatch_prepass(&mut self, cmd: vk::CommandBuffer, pipes: &Pipelines, fc: u64, history_only: bool) {
        let dev = self.ctx.dev.clone();
        if !self.initialized {
            self.initialize(cmd);
        }
        let p = (fc % 2) as usize;
        if let Some(rec) = &self.recorded {
            let sec = rec.cmds[p][usize::from(history_only)];
            // SAFETY: `cmd` is a recording primary outside a render pass; `sec` is a finished
            // SIMULTANEOUS_USE secondary of this chain.
            unsafe { dev.cmd_execute_commands(cmd, &[sec]) };
        } else {
            self.last_pipeline = vk::Pipeline::null();
            let len = if history_only { self.graph.history[p] } else { self.graph.prepass[p].len() };
            self.record_passes(&dev, cmd, pipes, p, len);
        }
        self.output_barrier = !history_only;
        self.last_pipeline = vk::Pipeline::null();
    }

    fn set_target(&mut self, p: usize, slot: usize, target: usize, view: vk::ImageView) -> Option<vk::DescriptorSet> {
        let t = *self.targets.get(p)?.get(slot)?.get(target)?;
        if t.view != view {
            let pass = self.graph.output[p].clone();
            self.write_set(t.set, &pass, self.out_buffers[slot], view);
            self.targets[p][slot][target].view = view;
        }
        Some(t.set)
    }

    pub fn forget_targets(&mut self) {
        for t in self.targets.iter_mut().flatten().flatten() {
            t.view = vk::ImageView::null();
        }
    }

    /// Synthesise generated frame `generation` of `count` after frame `fc` into `view`
    /// (GENERAL, made writable by the caller).
    #[allow(clippy::too_many_arguments)]
    pub fn dispatch_output(&mut self, cmd: vk::CommandBuffer, pipes: &Pipelines, fc: u64, count: usize, generation: usize, target: usize, view: vk::ImageView) {
        let dev = self.ctx.dev.clone();
        let p = (fc % 2) as usize;
        let slot = generation_slot(count, generation);
        let Some(set) = self.set_target(p, slot, target, view) else { return };
        let Some(pass) = pipes.pass(404) else { return };
        if self.output_barrier {
            match &self.out_bars[p] {
                BuiltBar::None => {}
                BuiltBar::Exec => barrier_exec(&dev, cmd),
                BuiltBar::Images(list) => barrier_images(&dev, cmd, list),
                BuiltBar::Global => barrier_all(&dev, cmd),
            }
            self.output_barrier = false;
        }
        self.bind(&dev, cmd, pass, set);
        let (gx, gy) = self.graph.output[p].groups;
        // SAFETY: `cmd` is recording with the synthesis pipeline and set bound.
        unsafe { dev.cmd_dispatch(cmd, gx, gy, 1) };
    }

    pub fn graph(&self) -> &Graph {
        &self.graph
    }

    pub fn replayed(&self) -> bool {
        self.recorded.is_some()
    }
}

fn alloc(ctx: &Ctx, pool: vk::DescriptorPool, layouts: &[vk::DescriptorSetLayout]) -> Option<Vec<vk::DescriptorSet>> {
    if layouts.is_empty() {
        return Some(Vec::new());
    }
    let ai = vk::DescriptorSetAllocateInfo::default().descriptor_pool(pool).set_layouts(layouts);
    // SAFETY: valid device, pool and layouts.
    let sets = unsafe { ctx.dev.allocate_descriptor_sets(&ai) }.ok()?;
    (sets.len() == layouts.len()).then_some(sets)
}

impl Drop for Chain4 {
    fn drop(&mut self) {
        let dev = self.ctx.dev.clone();
        // SAFETY: the owner made the device idle before dropping; every handle is this chain's.
        unsafe {
            if let Some(rec) = self.recorded.take() {
                if rec.pool != vk::CommandPool::null() {
                    dev.destroy_command_pool(rec.pool, None);
                }
            }
            if self.pool != vk::DescriptorPool::null() {
                dev.destroy_descriptor_pool(self.pool, None);
                self.pool = vk::DescriptorPool::null();
            }
        }
        self.res.destroy(&dev);
        self.arena.destroy(&dev);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn e(w: u32, h: u32) -> vk::Extent2D {
        vk::Extent2D { width: w, height: h }
    }

    #[test]
    fn spec_table_is_the_32_stages_in_order() {
        for (i, s) in SPECS.iter().enumerate() {
            assert_eq!(s.id, LSFG4_FIRST + i as u32);
            assert_eq!(spec_of(s.id), Some(s));
        }
        assert_eq!(spec_of(400), None);
        assert_eq!(spec_of(433), None);
        // Only 401 and 404 take the constant buffer; 401, 402 and 432 declare s1 alone.
        let ubo: Vec<u32> = SPECS.iter().filter(|s| s.buffers == 1).map(|s| s.id).collect();
        assert_eq!(ubo, vec![401, 404]);
        let only2: Vec<u32> = SPECS.iter().filter(|s| s.only_second_sampler).map(|s| s.id).collect();
        assert_eq!(only2, vec![401, 402, 432]);
        assert_eq!(spec_of(404).map(|s| s.bindings()), Some([(1, UBO), (2, SMP), (13, SAM), (1, STO)]));
        assert_eq!(spec_of(401).map(|s| s.bindings()), Some([(1, UBO), (1, SMP), (1, SAM), (8, STO)]));
    }

    #[test]
    fn constants_layout() {
        let b = constants_bytes(false, 1.25, 0.5);
        assert_eq!(b.len(), 32);
        assert_eq!(&b[0..16], &[0; 16]);
        assert_eq!(f32::from_le_bytes([b[16], b[17], b[18], b[19]]), 1.25);
        assert_eq!(f32::from_le_bytes([b[20], b[21], b[22], b[23]]), 0.5);
        assert_eq!(&b[24..32], &[0; 8]);
        let h = constants_bytes(true, 1.0, 0.25);
        assert_eq!(u32::from_le_bytes([h[8], h[9], h[10], h[11]]), 2);
        assert_eq!(u32::from_le_bytes([h[12], h[13], h[14], h[15]]), 1);
    }

    #[test]
    fn geometry_matches_mako() {
        // 1920x1080 at flow scale 0.8: 1536x864, shorter side 864 → 8 levels (ceil(864/512) = 2).
        let flow = flow_extent(e(1920, 1080), 0.8);
        assert_eq!(flow, e(1536, 864));
        assert_eq!(pyramid_levels(flow), 8);
        assert_eq!(level_extent(flow, 0), flow);
        assert_eq!(level_extent(flow, 3), e(192, 108));
        assert_eq!(level_extent(flow, 10), e(2, 1));
        assert_eq!(scaled_extent(flow, 0.5), e(768, 432));
        assert_eq!(scaled_extent(flow, 0.25), e(384, 216));
        // 1280x720 at 0.5: 640x360 → 7 levels.
        let f2 = flow_extent(e(1280, 720), 0.5);
        assert_eq!(f2, e(640, 360));
        assert_eq!(pyramid_levels(f2), 7);
        assert_eq!(pyramid_levels(e(4, 4)), 1);
        assert_eq!(pyramid_levels(e(4096, 4096)), 10);
        assert_eq!(groups(e(1920, 1080), 64, 64), (30, 17));
        assert_eq!(groups(e(1920, 1080), 16, 16), (120, 68));
        assert_eq!(ceil_div(0, 8), 1);
    }

    /// Image and dispatch counts against MAKO's constructor (lsfg40.cpp:137-190, 216-384).
    fn expected_images(l: usize, r: usize) -> usize {
        2 + l + 2 * l * 4 + 4 + (6 + 8 * (l + 1)) + 8 * (l + 1) + 8 * l + 2 * l + 2 * r + 4 * l + 2 + 2 + 3
    }
    fn expected_prepass(l: usize, r: usize) -> usize {
        let features = 6 * l;
        let motion: usize = (0..l).map(|lvl| 2 * (7 + if lvl < r { 6 } else { 0 } + 6)).sum();
        1 + usize::from(l > 7) + features + 5 + motion + 1
    }

    #[test]
    fn graph_counts_and_wiring() {
        for (src, scale) in [(e(1920, 1080), 0.8), (e(1280, 720), 0.5), (e(2560, 1440), 1.0), (e(800, 600), 0.25), (e(64, 48), 0.25)] {
            let g = Graph::new(src, scale, REFINED_LEVELS, false);
            let l = g.levels as usize;
            let r = g.refined as usize;
            assert!(g.wiring_ok(), "{src:?} {scale}");
            assert_eq!(g.images.len(), expected_images(l, r), "{src:?} {scale}");
            for p in 0..2 {
                assert_eq!(g.prepass[p].len(), expected_prepass(l, r), "{src:?} {scale}");
                assert_eq!(g.history[p], 1 + usize::from(l > 7) + 6 * l);
                assert_eq!(g.prepass[p][0].stage, 401);
                assert_eq!(g.prepass[p][0].sampled, vec![Ref::Input(p)]);
                assert_eq!(g.prepass[p].last().map(|x| x.stage), Some(403));
                // Batches never run past the end and always end on a pass boundary.
                let mut i = 0;
                while i < g.prepass[p].len() {
                    i += g.prepass[p][i].batch.max(1) as usize;
                }
                assert_eq!(i, g.prepass[p].len());
                // The history part ends on a batch boundary too.
                let mut i = 0;
                while i < g.history[p] {
                    i += g.prepass[p][i].batch.max(1) as usize;
                }
                assert_eq!(i, g.history[p]);
                assert_eq!(g.output[p].stage, 404);
                assert_eq!(g.output[p].storage, vec![Ref::Target]);
                assert_eq!(g.output[p].groups, groups(src, 16, 16));
            }
            // The two parities read each other's frame copies in 404.
            assert_eq!(g.output[0].sampled[0], g.output[1].sampled[1]);
            assert_eq!(g.output[0].sampled[1], g.output[1].sampled[0]);
            // Only the 404 pass writes the target; nothing in the prepass does.
            assert!(g.prepass.iter().flatten().all(|x| !x.storage.contains(&Ref::Target)));
            // The zero stand-in is never written.
            assert!(g.prepass.iter().flatten().all(|x| !x.storage.contains(&Ref::Img(g.zero))));
        }
    }

    #[test]
    fn independent_batches_share_no_written_image() {
        for overlap in [false, true] {
            independent_batches(Graph::new(e(1920, 1080), 0.8, REFINED_LEVELS, overlap));
        }
    }

    fn independent_batches(g: Graph) {
        for p in 0..2 {
            let mut i = 0;
            while i < g.prepass[p].len() {
                let n = g.prepass[p][i].batch.max(1) as usize;
                let batch = &g.prepass[p][i..i + n];
                for (a, x) in batch.iter().enumerate() {
                    for (b, y) in batch.iter().enumerate() {
                        if a == b {
                            continue;
                        }
                        for w in &x.storage {
                            // The sinks are written by several passes of a direction and never read.
                            if *w == Ref::Img(g.zero + 1) || *w == Ref::Img(g.zero + 2) {
                                continue;
                            }
                            assert!(!y.storage.contains(w), "write/write in a batch at {i}");
                            assert!(!y.sampled.contains(w), "write/read in a batch at {i}");
                        }
                    }
                }
                i += n;
            }
        }
    }

    #[test]
    fn binding_reflection() {
        // OpTypeSampler %2, OpTypeImage %3 sampled, OpTypeImage %4 storage, pointers, variables,
        // Binding decorations out of order.
        let mut w = vec![crate::lsfg::cache::SPIRV_MAGIC, 0x0001_0500, 0, 20, 0];
        let mut ins = |op: u32, args: &[u32]| {
            w.push(((args.len() as u32 + 1) << 16) | op);
            w.extend_from_slice(args);
        };
        ins(71, &[10, 33, 1]);
        ins(71, &[11, 33, 0]);
        ins(71, &[12, 33, 2]);
        ins(26, &[2]);
        ins(25, &[3, 1, 1, 0, 0, 0, 1, 0]);
        ins(25, &[4, 1, 1, 0, 0, 0, 2, 0]);
        ins(32, &[5, 0, 2]);
        ins(32, &[6, 0, 3]);
        ins(32, &[7, 0, 4]);
        ins(59, &[5, 11, 0]);
        ins(59, &[6, 10, 0]);
        ins(59, &[7, 12, 0]);
        ins(54, &[1, 1, 0, 1]);
        assert_eq!(module_bindings(&w), Some(vec![SMP, SAM, STO]));
        assert!(check_bindings(401, &w).is_err());
        assert_eq!(module_bindings(&[1, 2]), None);
    }

    /// With LSFG4_TEST_CACHE=<shaders.cache built from a Lossless Scaling 3.3 DLL by
    /// tools/lsfg4-fp16/hostcheck>, every LSFG 4 module (both precisions) matches the table.
    #[test]
    fn real_cache_matches_the_table() {
        let Ok(path) = std::env::var("LSFG4_TEST_CACHE") else { return };
        let set = crate::lsfg::cache::load(&path).expect("cache");
        assert!(set.lsfg4_complete(), "LSFG 4 not in {path}: {:?}", set.lsfg4_state);
        for m in set.lsfg4.iter().chain(set.lsfg4_fp16.iter()) {
            check_bindings(m.id, &m.words).unwrap_or_else(|e| panic!("{e}"));
            assert_eq!(m.words[1], 0x0001_0500, "shader {} SPIR-V version", m.id);
        }
        eprintln!("{}: 32 full, {} half precision, bindings match", path, set.lsfg4_fp16.len());
    }

    /// Every hazard inside a frame's prepass is covered: a read or second write of an image has an
    /// image barrier naming it after its last write, a write after a read has some barrier after
    /// that read; and 404 reads nothing left unflushed.
    #[test]
    fn precise_barriers_cover_every_hazard() {
        for overlap in [false, true] {
            barriers_cover(overlap);
        }
    }

    fn barriers_cover(overlap: bool) {
        for refined in 1..=REFINED_LEVELS {
            for (src, scale) in [(e(1920, 1080), 0.8), (e(1280, 720), 0.5), (e(256, 144), 0.8), (e(64, 48), 0.25)] {
                let g = Graph::new(src, scale, refined, overlap);
                for p in 0..2 {
                    let (plan, out) = plan_barriers(&g, p);
                    let passes = &g.prepass[p];
                    let mut starts = Vec::new();
                    let mut i = 0;
                    while i < passes.len() {
                        starts.push(i);
                        i += passes[i].batch.max(1) as usize;
                    }
                    let batch_of = |k: usize| starts.iter().rposition(|s| *s <= k).unwrap_or(0);
                    let names = |b: usize, x: usize| matches!(&plan[starts[b]], Bar::Images(l) if l.iter().any(|(i, _)| *i == x));
                    let any = |b: usize| plan[starts[b]] != Bar::None;
                    let img = |r: &Ref| if let Ref::Img(i) = r { Some(*i) } else { None };
                    let mut last_w: std::collections::HashMap<usize, usize> = Default::default();
                    let mut last_r: std::collections::HashMap<usize, usize> = Default::default();
                    for (b, s0) in starts.iter().enumerate() {
                        let n = passes[*s0].batch.max(1) as usize;
                        for x in &passes[*s0..*s0 + n] {
                            for r in x.sampled.iter().filter_map(img) {
                                if let Some(a) = last_w.get(&r) {
                                    assert!((a + 1..=b).any(|c| names(c, r)), "read of {r} in batch {b} after write in {a} (refined {refined}, {src:?})");
                                }
                            }
                            for w in x.storage.iter().filter_map(img) {
                                if let Some(a) = last_w.get(&w) {
                                    assert!((a + 1..=b).any(|c| names(c, w)), "rewrite of {w} in batch {b}");
                                }
                                if let Some(a) = last_r.get(&w) {
                                    assert!((a + 1..=b).any(any), "write of {w} in batch {b} after read in {a}");
                                }
                            }
                        }
                        for x in &passes[*s0..*s0 + n] {
                            for r in x.sampled.iter().filter_map(img) {
                                last_r.insert(r, b);
                            }
                            for w in x.storage.iter().filter_map(img) {
                                last_w.insert(w, b);
                            }
                        }
                    }
                    let _ = batch_of;
                    for r in g.output[p].sampled.iter().filter_map(img) {
                        if let Some(a) = last_w.get(&r) {
                            assert!(out.contains(&r) || (a + 1..starts.len()).any(|c| names(c, r)), "404 reads {r} unflushed");
                        }
                    }
                }
            }
        }
        let g = Graph::new(e(1920, 1080), 0.8, REFINED_LEVELS, overlap);
        let (plan, _) = plan_barriers(&g, 0);
        let mut i = 0;
        let (mut batches, mut none, mut exec) = (0, 0, 0);
        while i < g.prepass[0].len() {
            batches += 1;
            match plan[i] {
                Bar::None => none += 1,
                Bar::Exec => exec += 1,
                Bar::Images(_) => {}
            }
            i += g.prepass[0][i].batch.max(1) as usize;
        }
        eprintln!("1920x1080 at 0.8, overlap {overlap}: {batches} batches, {none} without a barrier, {exec} execution-only");
    }

    #[test]
    fn fewer_refined_levels_drop_only_refinement() {
        let full = Graph::new(e(1920, 1080), 0.8, 3, false);
        for r in 1..3u32 {
            let g = Graph::new(e(1920, 1080), 0.8, r, false);
            assert!(g.wiring_ok());
            assert_eq!(g.refined, r);
            assert_eq!(g.levels, full.levels);
            // 12 dispatches (411-415 + 432, both directions) per refined level fewer.
            assert_eq!(full.prepass[0].len() - g.prepass[0].len(), 12 * (3 - r) as usize);
            assert_eq!(g.images.len(), full.images.len() - 2 * (3 - r) as usize);
            assert_eq!(g.history, full.history);
        }
        assert_eq!(Graph::new(e(1920, 1080), 0.8, 7, false).refined, 3);
        assert_eq!(Graph::new(e(1920, 1080), 0.8, 0, false).refined, 1);
    }

    #[test]
    fn descriptor_counts_cover_every_set() {
        let g = Graph::new(e(1920, 1080), 0.8, REFINED_LEVELS, false);
        let out = (2 * GENERATION_SLOTS * MAX_TARGETS) as u32;
        let (sets, n) = g.descriptor_counts(out);
        assert_eq!(sets as usize, g.prepass[0].len() + g.prepass[1].len() + out as usize);
        // 401 per parity and every 404 set carry the constant buffer.
        assert_eq!(n[0], 2 + out);
        let sampled: u32 = g.prepass.iter().flatten().map(|p| p.sampled.len() as u32).sum::<u32>() + 13 * out;
        assert_eq!(n[2], sampled);
    }

    /// Runs frames through a graph with every pass replaced by a hash of its stage, groups and the
    /// values it reads; returns what 404 reads after each frame.
    fn flow_values(g: &Graph, frames: u64) -> Vec<Vec<u64>> {
        use std::collections::hash_map::DefaultHasher;
        use std::hash::{Hash, Hasher};
        let mut mem = vec![0u64; g.images.len()];
        let mut out = Vec::new();
        for f in 0..frames {
            let p = (f % 2) as usize;
            let val = |mem: &[u64], r: &Ref| match r {
                Ref::Img(i) => mem[*i],
                Ref::Input(_) => 1_000_000 + f,
                Ref::Target => 0,
            };
            // Every third frame only feeds the history, as a frame without generated ones does.
            let len = if f % 3 == 2 { g.history[p] } else { g.prepass[p].len() };
            let mut i = 0;
            while i < len {
                let n = g.prepass[p][i].batch.max(1) as usize;
                // A batch reads what was there before it.
                let before = mem.clone();
                for x in &g.prepass[p][i..i + n] {
                    let mut h = DefaultHasher::new();
                    (x.stage, x.groups).hash(&mut h);
                    for r in &x.sampled {
                        val(&before, r).hash(&mut h);
                    }
                    let h = h.finish();
                    for (k, r) in x.storage.iter().enumerate() {
                        if let Ref::Img(w) = r {
                            if *w != g.zero + 1 && *w != g.zero + 2 {
                                mem[*w] = h.wrapping_add(k as u64);
                            }
                        }
                    }
                }
                i += n;
            }
            if len > g.history[p] {
                out.push(g.output[p].sampled.iter().map(|r| val(&mem, r)).collect());
            }
        }
        out
    }

    /// The overlapped order computes exactly what MAKO's order does, with far fewer batches.
    #[test]
    fn overlap_changes_no_result() {
        let batches = |g: &Graph| {
            let (mut i, mut n) = (0, 0);
            while i < g.prepass[0].len() {
                i += g.prepass[0][i].batch.max(1) as usize;
                n += 1;
            }
            n
        };
        for refined in 1..=REFINED_LEVELS {
            for (src, scale) in [(e(1920, 1080), 0.8), (e(1920, 1080), 0.6), (e(1280, 720), 0.6), (e(256, 144), 0.8), (e(64, 48), 0.25)] {
                let old = Graph::new(src, scale, refined, false);
                let new = Graph::new(src, scale, refined, true);
                assert!(new.wiring_ok());
                assert_eq!(old.history, new.history);
                assert_eq!(old.prepass[0].len(), new.prepass[0].len());
                assert_eq!(flow_values(&old, 12), flow_values(&new, 12), "{src:?} {scale} refined {refined}");
                assert!(batches(&new) < batches(&old));
                let px = |g: &Graph| g.images.iter().map(|i| i.extent.width as u64 * i.extent.height as u64 * 4).sum::<u64>() / 1024;
                eprintln!("{}x{} at {scale}, detail {refined}: {} -> {} batches, images up to {} -> {} KiB", src.width, src.height, batches(&old), batches(&new), px(&old), px(&new));
            }
        }
    }
}
