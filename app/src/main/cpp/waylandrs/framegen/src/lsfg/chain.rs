// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Rust port of Bannerlator's `winlator/lsfg/lsfg_{mipmaps,alpha,beta,gamma,delta,generate,
// chain}.{hpp,cpp}`, ported into Bannerlator's compositor from WinNative (GPL-3.0-or-later),
// whose LSFG port is credited to Camille LaVey / the Eden Emulator Project and follows upstream
// lsfg-vk (PancakeTAS). Same images, descriptor wiring, barriers and dispatch order as the C++.
//
// One deliberate difference: the C++ gives each of the 7 gamma and 3 delta instances its own
// copy of the 5 / 10 compute pipelines (65 identical pipelines); here the instances share one
// set (15). The pipelines are built from the same modules with the same layouts and every
// dispatch binds pipeline + set exactly as before, so the GPU work is the same and a chain
// rebuild (resize, flow-scale step) compiles 50 fewer pipelines.

use ash::vk;

use super::common::*;
use super::shaders::Shaders;
use super::cache::{SHADER_GENERATE, SHADER_MIPMAPS};

const UBO: vk::DescriptorType = vk::DescriptorType::UNIFORM_BUFFER;
const SMP: vk::DescriptorType = vk::DescriptorType::SAMPLER;
const SAM: vk::DescriptorType = vk::DescriptorType::SAMPLED_IMAGE;
const STO: vk::DescriptorType = vk::DescriptorType::STORAGE_IMAGE;

const ALPHA_STAGES: usize = 4;
const BETA_STAGES: usize = 5;
const BETA_OUTPUTS: usize = 6;
const GAMMA_STAGES: usize = 5;
const DELTA_STAGES: usize = 10;
const FIRST_DELTA_LEVEL: usize = 4;
const LAST_DELTA_LEVEL: usize = MIP_LEVELS - 1;
const DELTA_INSTANCES: usize = LAST_DELTA_LEVEL + 1 - FIRST_DELTA_LEVEL;

const FIXED_DESCRIPTOR_SETS: u32 = 64;
const DESCRIPTOR_SETS_PER_SLOT: u32 = 112;

type Ds = vk::DescriptorSet;
type History = [[ImgId; 2]; HISTORY_SLOTS];
const NULL_DS: Ds = vk::DescriptorSet::null();

fn has_delta(i: usize) -> bool {
    (FIRST_DELTA_LEVEL..=LAST_DELTA_LEVEL).contains(&i)
}

fn halve(e: vk::Extent2D) -> vk::Extent2D {
    vk::Extent2D { width: (e.width + 1) >> 1, height: (e.height + 1) >> 1 }
}

fn pass<'a>(passes: &'a [Pass], i: usize) -> Option<&'a Pass> {
    passes.get(i)
}

/// Bind pass `i` (pipeline + set) when it exists.
fn bind(passes: &[Pass], i: usize, dev: &ash::Device, cmd: vk::CommandBuffer, set: Ds) {
    if let Some(p) = pass(passes, i) {
        p.bind(dev, cmd, set);
    }
}

fn layouts_of(passes: &[Pass], idx: &[usize]) -> Option<Vec<vk::DescriptorSetLayout>> {
    idx.iter().map(|i| pass(passes, *i).map(|p| p.set_layout)).collect()
}

// ---- mipmaps -------------------------------------------------------------------------------

struct Mipmaps {
    frames: [ImgId; 2],
    pass: usize,
    sets: [Ds; 2],
    flow_extent: vk::Extent2D,
    out: [ImgId; MIP_LEVELS],
}

impl Mipmaps {
    #[allow(clippy::too_many_arguments)]
    fn new(
        ctx: &Ctx,
        arena: &mut Arena,
        res: &mut Resources,
        pool: vk::DescriptorPool,
        passes: &[Pass],
        pass_i: usize,
        frames: [ImgId; 2],
        flow_scale: f32,
    ) -> Option<Mipmaps> {
        let input = arena.extent(frames[0]);
        let flow_extent = vk::Extent2D {
            width: ((input.width as f32 * flow_scale) as u32).max(1),
            height: ((input.height as f32 * flow_scale) as u32).max(1),
        };
        let mut out = [0; MIP_LEVELS];
        for (i, o) in out.iter_mut().enumerate() {
            let e = vk::Extent2D { width: (flow_extent.width >> i).max(1), height: (flow_extent.height >> i).max(1) };
            *o = arena.create(ctx, e, FLOW_FORMAT)?;
        }
        let l = layouts_of(passes, &[pass_i, pass_i])?;
        let sets = alloc_sets(ctx, pool, &l)?;
        let sampler = res.sampler_default(ctx);
        let buffer = res.buffer(ctx, 0.0, false, false);
        for (i, set) in sets.iter().enumerate() {
            Writer::new(*set)
                .ubo(buffer, CONSTANTS_SIZE)
                .sampler(sampler)
                .sampled(arena.view(frames[i]))
                .storage_ids(arena, &out)
                .build(&ctx.dev);
        }
        Some(Mipmaps { frames, pass: pass_i, sets: [sets[0], sets[1]], flow_extent, out })
    }

    fn dispatch(&self, dev: &ash::Device, cmd: vk::CommandBuffer, arena: &mut Arena, passes: &[Pass], fc: u64) {
        let slot = (fc % 2) as usize;
        let mut b = Barriers::default();
        b.w2r(arena, self.frames[slot]).r2w_all(arena, &self.out);
        b.build(dev, cmd);
        bind(passes, self.pass, dev, cmd, self.sets[slot]);
        dispatch(dev, cmd, groups(self.flow_extent.width, 6), groups(self.flow_extent.height, 6));
    }
}

// ---- alpha ---------------------------------------------------------------------------------

struct Alpha {
    input: ImgId,
    temp1: ImgId,
    temp2: ImgId,
    temp3: [ImgId; 2],
    out: History,
    sets: [Ds; ALPHA_STAGES - 1],
    last: [Ds; HISTORY_SLOTS],
}

impl Alpha {
    fn new(
        ctx: &Ctx,
        arena: &mut Arena,
        res: &mut Resources,
        pool: vk::DescriptorPool,
        passes: &[Pass],
        ap: [usize; ALPHA_STAGES],
        input: ImgId,
    ) -> Option<Alpha> {
        let half = halve(arena.extent(input));
        let quarter = halve(half);
        let temp1 = arena.create(ctx, half, DEFAULT_FORMAT)?;
        let temp2 = arena.create(ctx, half, DEFAULT_FORMAT)?;
        let mut temp3 = [0; 2];
        let mut out = [[0; 2]; HISTORY_SLOTS];
        for i in 0..2 {
            temp3[i] = arena.create(ctx, quarter, DEFAULT_FORMAT)?;
            for slot in out.iter_mut() {
                slot[i] = arena.create(ctx, quarter, DEFAULT_FORMAT)?;
            }
        }
        let l = layouts_of(passes, &[ap[0], ap[1], ap[2], ap[3], ap[3], ap[3]])?;
        let s = alloc_sets(ctx, pool, &l)?;
        let sampler = res.sampler_default(ctx);
        let dev = &ctx.dev;
        Writer::new(s[0]).sampler(sampler).sampled(arena.view(input)).storage(arena.view(temp1)).build(dev);
        Writer::new(s[1]).sampler(sampler).sampled(arena.view(temp1)).storage(arena.view(temp2)).build(dev);
        Writer::new(s[2]).sampler(sampler).sampled(arena.view(temp2)).storage_ids(arena, &temp3).build(dev);
        for (i, set) in s[3..6].iter().enumerate() {
            Writer::new(*set).sampler(sampler).sampled_ids(arena, &temp3).storage_ids(arena, &out[i]).build(dev);
        }
        Some(Alpha { input, temp1, temp2, temp3, out, sets: [s[0], s[1], s[2]], last: [s[3], s[4], s[5]] })
    }

    fn push_barriers(&self, b: &mut Barriers, arena: &mut Arena, fc: u64, stage: usize) {
        match stage {
            0 => {
                b.w2r(arena, self.input).r2w(arena, self.temp1);
            }
            1 => {
                b.w2r(arena, self.temp1).r2w(arena, self.temp2);
            }
            2 => {
                b.w2r(arena, self.temp2).r2w_all(arena, &self.temp3);
            }
            _ => {
                b.w2r_all(arena, &self.temp3).r2w_all(arena, &self.out[(fc % HISTORY_SLOTS as u64) as usize]);
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn dispatch_stage(&self, dev: &ash::Device, cmd: vk::CommandBuffer, arena: &Arena, passes: &[Pass], ap: [usize; ALPHA_STAGES], fc: u64, stage: usize) {
        let e = if stage < 2 { arena.extent(self.temp1) } else { arena.extent(self.temp3[0]) };
        let set = if stage < ALPHA_STAGES - 1 { self.sets[stage] } else { self.last[(fc % HISTORY_SLOTS as u64) as usize] };
        if let Some(p) = pass(passes, ap[stage]) {
            p.bind_set(dev, cmd, set);
        }
        dispatch(dev, cmd, groups(e.width, 3), groups(e.height, 3));
    }
}

// ---- beta ----------------------------------------------------------------------------------

struct Beta {
    inputs: History,
    pass: [usize; BETA_STAGES],
    first: [Ds; HISTORY_SLOTS],
    sets: [Ds; BETA_STAGES - 1],
    temp1: [ImgId; 2],
    temp2: [ImgId; 2],
    out: [ImgId; BETA_OUTPUTS],
}

impl Beta {
    fn new(
        ctx: &Ctx,
        arena: &mut Arena,
        res: &mut Resources,
        pool: vk::DescriptorPool,
        passes: &[Pass],
        bp: [usize; BETA_STAGES],
        inputs: History,
    ) -> Option<Beta> {
        let extent = arena.extent(inputs[0][0]);
        let mut temp1 = [0; 2];
        let mut temp2 = [0; 2];
        for i in 0..2 {
            temp1[i] = arena.create(ctx, extent, DEFAULT_FORMAT)?;
            temp2[i] = arena.create(ctx, extent, DEFAULT_FORMAT)?;
        }
        let mut out = [0; BETA_OUTPUTS];
        for (i, o) in out.iter_mut().enumerate() {
            let e = vk::Extent2D { width: extent.width >> i, height: extent.height >> i };
            *o = arena.create(ctx, e, FLOW_FORMAT)?;
        }
        let l = layouts_of(passes, &[bp[0], bp[0], bp[0], bp[1], bp[2], bp[3], bp[4]])?;
        let s = alloc_sets(ctx, pool, &l)?;
        let sampler = res.sampler_default(ctx);
        let border = res.sampler(ctx, vk::SamplerAddressMode::CLAMP_TO_BORDER, vk::CompareOp::NEVER, true);
        let dev = &ctx.dev;
        for i in 0..HISTORY_SLOTS {
            Writer::new(s[i])
                .sampler(border)
                .sampled_ids(arena, &inputs[(i + 1) % HISTORY_SLOTS])
                .sampled_ids(arena, &inputs[(i + 2) % HISTORY_SLOTS])
                .sampled_ids(arena, &inputs[i % HISTORY_SLOTS])
                .storage_ids(arena, &temp1)
                .build(dev);
        }
        Writer::new(s[3]).sampler(sampler).sampled_ids(arena, &temp1).storage_ids(arena, &temp2).build(dev);
        Writer::new(s[4]).sampler(sampler).sampled_ids(arena, &temp2).storage_ids(arena, &temp1).build(dev);
        Writer::new(s[5]).sampler(sampler).sampled_ids(arena, &temp1).storage_ids(arena, &temp2).build(dev);
        let half_ts = res.buffer(ctx, 0.5, false, false);
        Writer::new(s[6])
            .ubo(half_ts, CONSTANTS_SIZE)
            .sampler(sampler)
            .sampled_ids(arena, &temp2)
            .storage_ids(arena, &out)
            .build(dev);
        Some(Beta { inputs, pass: bp, first: [s[0], s[1], s[2]], sets: [s[3], s[4], s[5], s[6]], temp1, temp2, out })
    }

    fn dispatch(&self, dev: &ash::Device, cmd: vk::CommandBuffer, arena: &mut Arena, passes: &[Pass], fc: u64) {
        let e = arena.extent(self.temp1[0]);
        let (gx, gy) = (groups(e.width, 3), groups(e.height, 3));
        let mut b = Barriers::default();
        for slot in &self.inputs {
            b.w2r_all(arena, slot);
        }
        b.r2w_all(arena, &self.temp1).build(dev, cmd);
        bind(passes, self.pass[0], dev, cmd, self.first[(fc % HISTORY_SLOTS as u64) as usize]);
        dispatch(dev, cmd, gx, gy);

        b.w2r_all(arena, &self.temp1).r2w_all(arena, &self.temp2).build(dev, cmd);
        bind(passes, self.pass[1], dev, cmd, self.sets[0]);
        dispatch(dev, cmd, gx, gy);

        b.w2r_all(arena, &self.temp2).r2w_all(arena, &self.temp1).build(dev, cmd);
        bind(passes, self.pass[2], dev, cmd, self.sets[1]);
        dispatch(dev, cmd, gx, gy);

        b.w2r_all(arena, &self.temp1).r2w_all(arena, &self.temp2).build(dev, cmd);
        bind(passes, self.pass[3], dev, cmd, self.sets[2]);
        dispatch(dev, cmd, gx, gy);

        b.w2r_all(arena, &self.temp2).r2w_all(arena, &self.out).build(dev, cmd);
        bind(passes, self.pass[4], dev, cmd, self.sets[3]);
        dispatch(dev, cmd, groups(e.width, 5), groups(e.height, 5));
    }
}

// ---- gamma ---------------------------------------------------------------------------------

#[derive(Clone, Copy, Default)]
struct GammaGen {
    first: [Ds; HISTORY_SLOTS],
    sets: [Ds; GAMMA_STAGES - 1],
}

struct Gamma {
    inputs: History,
    flow_input: ImgId,
    previous: Option<ImgId>,
    gens: [GammaGen; GENERATION_SLOTS],
    temp1: [ImgId; 3],
    temp2: [ImgId; 2],
    out: ImgId,
}

impl Gamma {
    #[allow(clippy::too_many_arguments)]
    fn new(
        ctx: &Ctx,
        arena: &mut Arena,
        res: &mut Resources,
        pool: vk::DescriptorPool,
        passes: &[Pass],
        gp: [usize; GAMMA_STAGES],
        inputs: History,
        flow_input: ImgId,
        previous: Option<ImgId>,
    ) -> Option<Gamma> {
        let extent = arena.extent(inputs[0][0]);
        let mut temp1 = [0; 3];
        for t in temp1.iter_mut() {
            *t = arena.create(ctx, extent, DEFAULT_FORMAT)?;
        }
        let mut temp2 = [0; 2];
        for t in temp2.iter_mut() {
            *t = arena.create(ctx, extent, DEFAULT_FORMAT)?;
        }
        let out = arena.create(ctx, extent, MOTION_FORMAT)?;
        let mut idx = Vec::new();
        for _ in 0..GENERATION_SLOTS {
            idx.extend([gp[0], gp[0], gp[0], gp[1], gp[2], gp[3], gp[4]]);
        }
        let l = layouts_of(passes, &idx)?;
        let s = alloc_sets(ctx, pool, &l)?;
        let previous_image = match previous {
            Some(p) => p,
            None => res.dummy(ctx, arena, MOTION_FORMAT)?,
        };
        let sampler = res.sampler_default(ctx);
        let border = res.sampler(ctx, vk::SamplerAddressMode::CLAMP_TO_BORDER, vk::CompareOp::NEVER, true);
        let edge = res.sampler(ctx, vk::SamplerAddressMode::CLAMP_TO_EDGE, vk::CompareOp::ALWAYS, false);
        let dev = &ctx.dev;
        let mut gens = [GammaGen::default(); GENERATION_SLOTS];
        let mut next = 0;
        for (slot, g) in gens.iter_mut().enumerate() {
            let buffer = res.buffer(ctx, slot_timestamp(slot), previous.is_none(), false);
            for f in g.first.iter_mut() {
                *f = s[next];
                next += 1;
            }
            for d in g.sets.iter_mut() {
                *d = s[next];
                next += 1;
            }
            for i in 0..HISTORY_SLOTS {
                Writer::new(g.first[i])
                    .ubo(buffer, CONSTANTS_SIZE)
                    .sampler(border)
                    .sampler(edge)
                    .sampled_ids(arena, &inputs[(i + 2) % HISTORY_SLOTS])
                    .sampled_ids(arena, &inputs[i % HISTORY_SLOTS])
                    .sampled(arena.view(previous_image))
                    .storage_ids(arena, &temp1)
                    .build(dev);
            }
            Writer::new(g.sets[0]).sampler(sampler).sampled_ids(arena, &temp1).storage_ids(arena, &temp2).build(dev);
            Writer::new(g.sets[1])
                .sampler(sampler)
                .sampled_ids(arena, &temp2)
                .storage(arena.view(temp1[0]))
                .storage(arena.view(temp1[1]))
                .build(dev);
            Writer::new(g.sets[2])
                .sampler(sampler)
                .sampled(arena.view(temp1[0]))
                .sampled(arena.view(temp1[1]))
                .storage_ids(arena, &temp2)
                .build(dev);
            Writer::new(g.sets[3])
                .ubo(buffer, CONSTANTS_SIZE)
                .sampler(sampler)
                .sampler(edge)
                .sampled_ids(arena, &temp2)
                .sampled(arena.view(previous_image))
                .sampled(arena.view(flow_input))
                .storage(arena.view(out))
                .build(dev);
        }
        Some(Gamma { inputs, flow_input, previous, gens, temp1, temp2, out })
    }

    fn push_step_barriers(&self, b: &mut Barriers, arena: &mut Arena, fc: u64, step: usize) {
        let history = (fc % HISTORY_SLOTS as u64) as usize;
        let previous_history = ((fc + 2) % HISTORY_SLOTS as u64) as usize;
        match step {
            0 => {
                b.w2r_all(arena, &self.inputs[previous_history])
                    .w2r_all(arena, &self.inputs[history])
                    .w2r_opt(arena, self.previous)
                    .r2w_all(arena, &self.temp1);
            }
            1 => {
                b.w2r_all(arena, &self.temp1).r2w_all(arena, &self.temp2);
            }
            2 => {
                b.w2r_all(arena, &self.temp2).r2w(arena, self.temp1[0]).r2w(arena, self.temp1[1]);
            }
            3 => {
                b.w2r(arena, self.temp1[0]).w2r(arena, self.temp1[1]).r2w_all(arena, &self.temp2);
            }
            _ => {
                b.w2r_all(arena, &self.temp2)
                    .w2r_opt(arena, self.previous)
                    .w2r(arena, self.flow_input)
                    .r2w(arena, self.out);
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn dispatch_step(&self, dev: &ash::Device, cmd: vk::CommandBuffer, arena: &Arena, passes: &[Pass], gp: [usize; GAMMA_STAGES], fc: u64, slot: usize, step: usize) {
        let Some(g) = self.gens.get(slot) else { return };
        let e = arena.extent(self.temp1[0]);
        let history = (fc % HISTORY_SLOTS as u64) as usize;
        if step == 0 {
            bind(passes, gp[0], dev, cmd, g.first[history]);
        } else {
            bind(passes, gp[step], dev, cmd, g.sets[step - 1]);
        }
        dispatch(dev, cmd, groups(e.width, 3), groups(e.height, 3));
    }
}

// ---- delta ---------------------------------------------------------------------------------

#[derive(Clone, Copy, Default)]
struct DeltaGen {
    first: [Ds; HISTORY_SLOTS],
    sixth: [Ds; HISTORY_SLOTS],
    sets: [Ds; DELTA_STAGES - 2],
}

struct Delta {
    inputs: History,
    flow_input: ImgId,
    previous_gamma: Option<ImgId>,
    previous1: Option<ImgId>,
    previous2: Option<ImgId>,
    gens: [DeltaGen; GENERATION_SLOTS],
    temp1: [ImgId; 3],
    temp2: [ImgId; 2],
    out1: ImgId,
    out2: ImgId,
}

impl Delta {
    #[allow(clippy::too_many_arguments)]
    fn new(
        ctx: &Ctx,
        arena: &mut Arena,
        res: &mut Resources,
        pool: vk::DescriptorPool,
        passes: &[Pass],
        dp: [usize; DELTA_STAGES],
        inputs: History,
        flow_input: ImgId,
        previous_gamma: Option<ImgId>,
        previous1: Option<ImgId>,
        previous2: Option<ImgId>,
    ) -> Option<Delta> {
        let extent = arena.extent(inputs[0][0]);
        let mut temp1 = [0; 3];
        for t in temp1.iter_mut() {
            *t = arena.create(ctx, extent, DEFAULT_FORMAT)?;
        }
        let mut temp2 = [0; 2];
        for t in temp2.iter_mut() {
            *t = arena.create(ctx, extent, DEFAULT_FORMAT)?;
        }
        let out1 = arena.create(ctx, extent, MOTION_FORMAT)?;
        let out2 = arena.create(ctx, extent, MOTION_FORMAT)?;
        let mut idx = Vec::new();
        for _ in 0..GENERATION_SLOTS {
            idx.extend([dp[0], dp[0], dp[0], dp[1], dp[2], dp[3], dp[4], dp[5], dp[5], dp[5], dp[6], dp[7], dp[8], dp[9]]);
        }
        let l = layouts_of(passes, &idx)?;
        let s = alloc_sets(ctx, pool, &l)?;
        let dummy = res.dummy(ctx, arena, MOTION_FORMAT)?;
        let pg = previous_gamma.unwrap_or(dummy);
        let p1 = previous1.unwrap_or(dummy);
        let p2 = previous2.unwrap_or(dummy);
        let sampler = res.sampler_default(ctx);
        let border = res.sampler(ctx, vk::SamplerAddressMode::CLAMP_TO_BORDER, vk::CompareOp::NEVER, true);
        let edge = res.sampler(ctx, vk::SamplerAddressMode::CLAMP_TO_EDGE, vk::CompareOp::ALWAYS, false);
        let dev = &ctx.dev;
        let mut gens = [DeltaGen::default(); GENERATION_SLOTS];
        let mut next = 0;
        for (slot, g) in gens.iter_mut().enumerate() {
            let buffer = res.buffer(ctx, slot_timestamp(slot), false, previous_gamma.is_none());
            for f in g.first.iter_mut() {
                *f = s[next];
                next += 1;
            }
            for d in g.sets[..4].iter_mut() {
                *d = s[next];
                next += 1;
            }
            for f in g.sixth.iter_mut() {
                *f = s[next];
                next += 1;
            }
            for d in g.sets[4..].iter_mut() {
                *d = s[next];
                next += 1;
            }
            for i in 0..HISTORY_SLOTS {
                Writer::new(g.first[i])
                    .ubo(buffer, CONSTANTS_SIZE)
                    .sampler(border)
                    .sampler(edge)
                    .sampled_ids(arena, &inputs[(i + 2) % HISTORY_SLOTS])
                    .sampled_ids(arena, &inputs[i % HISTORY_SLOTS])
                    .sampled(arena.view(pg))
                    .storage_ids(arena, &temp1)
                    .build(dev);
                Writer::new(g.sixth[i])
                    .ubo(buffer, CONSTANTS_SIZE)
                    .sampler(border)
                    .sampler(edge)
                    .sampled_ids(arena, &inputs[(i + 2) % HISTORY_SLOTS])
                    .sampled_ids(arena, &inputs[i % HISTORY_SLOTS])
                    .sampled(arena.view(pg))
                    .sampled(arena.view(p1))
                    .storage(arena.view(temp2[0]))
                    .build(dev);
            }
            let v = |id: ImgId| arena.view(id);
            Writer::new(g.sets[0]).sampler(sampler).sampled_ids(arena, &temp1).storage_ids(arena, &temp2).build(dev);
            Writer::new(g.sets[1]).sampler(sampler).sampled_ids(arena, &temp2).storage(v(temp1[0])).storage(v(temp1[1])).build(dev);
            Writer::new(g.sets[2]).sampler(sampler).sampled(v(temp1[0])).sampled(v(temp1[1])).storage_ids(arena, &temp2).build(dev);
            Writer::new(g.sets[3])
                .ubo(buffer, CONSTANTS_SIZE)
                .sampler(sampler)
                .sampler(edge)
                .sampled_ids(arena, &temp2)
                .sampled(v(pg))
                .sampled(v(flow_input))
                .storage(v(out1))
                .build(dev);
            Writer::new(g.sets[4]).sampler(sampler).sampled(v(temp2[0])).storage(v(temp1[0])).build(dev);
            Writer::new(g.sets[5]).sampler(sampler).sampled(v(temp1[0])).storage(v(temp2[0])).build(dev);
            Writer::new(g.sets[6]).sampler(sampler).sampled(v(temp2[0])).storage(v(temp1[0])).build(dev);
            Writer::new(g.sets[7])
                .ubo(buffer, CONSTANTS_SIZE)
                .sampler(sampler)
                .sampler(edge)
                .sampled(v(temp1[0]))
                .sampled(v(p2))
                .storage(v(out2))
                .build(dev);
        }
        Some(Delta { inputs, flow_input, previous_gamma, previous1, previous2, gens, temp1, temp2, out1, out2 })
    }

    fn push_step_barriers(&self, b: &mut Barriers, arena: &mut Arena, fc: u64, step: usize) {
        let history = (fc % HISTORY_SLOTS as u64) as usize;
        let previous_history = ((fc + 2) % HISTORY_SLOTS as u64) as usize;
        match step {
            0 => {
                b.w2r_all(arena, &self.inputs[previous_history])
                    .w2r_all(arena, &self.inputs[history])
                    .w2r_opt(arena, self.previous_gamma)
                    .r2w_all(arena, &self.temp1);
            }
            1 | 3 => {
                b.w2r_all(arena, &self.temp1).r2w_all(arena, &self.temp2);
            }
            2 => {
                b.w2r_all(arena, &self.temp2).r2w_all(arena, &self.temp1);
            }
            4 => {
                b.w2r_all(arena, &self.temp2)
                    .w2r_opt(arena, self.previous_gamma)
                    .w2r(arena, self.flow_input)
                    .r2w(arena, self.out1);
            }
            5 => {
                b.w2r_all(arena, &self.inputs[previous_history])
                    .w2r_all(arena, &self.inputs[history])
                    .w2r_opt(arena, self.previous_gamma)
                    .w2r_opt(arena, self.previous1)
                    .r2w_all(arena, &self.temp2);
            }
            6 | 8 => {
                b.w2r_all(arena, &self.temp2).r2w(arena, self.temp1[0]).r2w(arena, self.temp1[1]);
            }
            7 => {
                b.w2r(arena, self.temp1[0]).w2r(arena, self.temp1[1]).r2w_all(arena, &self.temp2);
            }
            _ => {
                b.w2r(arena, self.temp1[0])
                    .w2r(arena, self.temp1[1])
                    .w2r_opt(arena, self.previous2)
                    .r2w(arena, self.out2);
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn dispatch_step(&self, dev: &ash::Device, cmd: vk::CommandBuffer, arena: &Arena, passes: &[Pass], dp: [usize; DELTA_STAGES], fc: u64, slot: usize, step: usize) {
        let Some(g) = self.gens.get(slot) else { return };
        let e = arena.extent(self.temp1[0]);
        let history = (fc % HISTORY_SLOTS as u64) as usize;
        let set = match step {
            0 => g.first[history],
            5 => g.sixth[history],
            s if s < 5 => g.sets[s - 1],
            s => g.sets.get(s - 2).copied().unwrap_or(NULL_DS),
        };
        if let Some(i) = dp.get(step) {
            bind(passes, *i, dev, cmd, set);
        }
        dispatch(dev, cmd, groups(e.width, 3), groups(e.height, 3));
    }
}

// ---- generate ------------------------------------------------------------------------------

#[derive(Clone, Copy, Default)]
struct Target {
    sets: [Ds; 2],
    view: vk::ImageView,
}

#[derive(Clone, Copy, Default)]
struct GenSlot {
    targets: [Target; MAX_TARGETS],
    buffer: vk::Buffer,
}

struct Generate {
    frames: [ImgId; 2],
    motion: ImgId,
    detail1: ImgId,
    detail2: ImgId,
    sampler: vk::Sampler,
    edge: vk::Sampler,
    pass: usize,
    gens: [GenSlot; GENERATION_SLOTS],
}

impl Generate {
    #[allow(clippy::too_many_arguments)]
    fn new(
        ctx: &Ctx,
        res: &mut Resources,
        pool: vk::DescriptorPool,
        passes: &[Pass],
        pass_i: usize,
        frames: [ImgId; 2],
        motion: ImgId,
        detail1: ImgId,
        detail2: ImgId,
    ) -> Option<Generate> {
        let sampler = res.sampler_default(ctx);
        let edge = res.sampler(ctx, vk::SamplerAddressMode::CLAMP_TO_EDGE, vk::CompareOp::ALWAYS, false);
        let total = GENERATION_SLOTS * MAX_TARGETS * 2;
        let l = layouts_of(passes, &vec![pass_i; total])?;
        let s = alloc_sets(ctx, pool, &l)?;
        let mut gens = [GenSlot::default(); GENERATION_SLOTS];
        let mut next = 0;
        for (slot, g) in gens.iter_mut().enumerate() {
            g.buffer = res.buffer(ctx, slot_timestamp(slot), false, false);
            for t in g.targets.iter_mut() {
                for set in t.sets.iter_mut() {
                    *set = s[next];
                    next += 1;
                }
            }
        }
        Some(Generate { frames, motion, detail1, detail2, sampler, edge, pass: pass_i, gens })
    }

    fn set_target(&mut self, dev: &ash::Device, arena: &Arena, slot: usize, target: usize, view: vk::ImageView) {
        let Some(g) = self.gens.get_mut(slot) else { return };
        let buffer = g.buffer;
        let Some(entry) = g.targets.get_mut(target) else { return };
        if entry.view == view {
            return;
        }
        entry.view = view;
        for (i, set) in entry.sets.iter().enumerate() {
            Writer::new(*set)
                .ubo(buffer, CONSTANTS_SIZE)
                .sampler(self.sampler)
                .sampler(self.edge)
                .sampled(arena.view(self.frames[1 - i]))
                .sampled(arena.view(self.frames[i]))
                .sampled(arena.view(self.motion))
                .sampled(arena.view(self.detail1))
                .sampled(arena.view(self.detail2))
                .storage(view)
                .build(dev);
        }
    }

    fn forget_targets(&mut self) {
        for g in self.gens.iter_mut() {
            for t in g.targets.iter_mut() {
                t.view = vk::ImageView::null();
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn dispatch(&self, dev: &ash::Device, cmd: vk::CommandBuffer, arena: &mut Arena, passes: &[Pass], fc: u64, slot: usize, target: usize, image: vk::Image, extent: vk::Extent2D) {
        let Some(entry) = self.gens.get(slot).and_then(|g| g.targets.get(target)) else { return };
        let mut b = Barriers::default();
        b.w2r_all(arena, &self.frames)
            .w2r(arena, self.motion)
            .w2r(arena, self.detail1)
            .w2r(arena, self.detail2)
            .discard_to_write(image)
            .build(dev, cmd);
        bind(passes, self.pass, dev, cmd, entry.sets[(fc % 2) as usize]);
        dispatch(dev, cmd, groups(extent.width, 4), groups(extent.height, 4));
        let after = crate::vkutil::image_barrier(
            image,
            vk::AccessFlags::SHADER_WRITE,
            vk::AccessFlags::COLOR_ATTACHMENT_WRITE | vk::AccessFlags::TRANSFER_READ,
            vk::ImageLayout::GENERAL,
            vk::ImageLayout::GENERAL,
        );
        // SAFETY: `cmd` is recording; `image` is the caller's live ring image.
        unsafe {
            dev.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT | vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[after],
            )
        };
    }
}

// ---- chain ---------------------------------------------------------------------------------

/// The whole LSFG chain at one size (`LsfgChain`). Dropping it destroys every object it made;
/// the owner makes the device idle first.
pub struct Chain {
    ctx: Ctx,
    arena: Arena,
    res: Resources,
    pool: vk::DescriptorPool,
    passes: Vec<Pass>,
    frames: [ImgId; 2],
    mip: Option<Mipmaps>,
    ap: [usize; ALPHA_STAGES],
    alpha: Vec<Alpha>,
    beta: Option<Beta>,
    gp: [usize; GAMMA_STAGES],
    gamma: Vec<Gamma>,
    dp: [usize; DELTA_STAGES],
    delta: Vec<Delta>,
    gen: Option<Generate>,
}

type PassSpec = &'static [(u32, vk::DescriptorType)];

const MIP_SPEC: PassSpec = &[(1, UBO), (1, SMP), (1, SAM), (MIP_LEVELS as u32, STO)];
const ALPHA_SPECS: [PassSpec; ALPHA_STAGES] = [
    &[(1, SMP), (1, SAM), (1, STO)],
    &[(1, SMP), (1, SAM), (1, STO)],
    &[(1, SMP), (1, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
];
const BETA_SPECS: [PassSpec; BETA_STAGES] = [
    &[(1, SMP), (6, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
    &[(1, UBO), (1, SMP), (2, SAM), (6, STO)],
];
const GAMMA_SPECS: [PassSpec; GAMMA_STAGES] = [
    &[(1, UBO), (2, SMP), (5, SAM), (3, STO)],
    &[(1, SMP), (3, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
    &[(1, UBO), (2, SMP), (4, SAM), (1, STO)],
];
const DELTA_SPECS: [PassSpec; DELTA_STAGES] = [
    &[(1, UBO), (2, SMP), (5, SAM), (3, STO)],
    &[(1, SMP), (3, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
    &[(1, SMP), (2, SAM), (2, STO)],
    &[(1, UBO), (2, SMP), (4, SAM), (1, STO)],
    &[(1, UBO), (2, SMP), (6, SAM), (1, STO)],
    &[(1, SMP), (1, SAM), (1, STO)],
    &[(1, SMP), (1, SAM), (1, STO)],
    &[(1, SMP), (1, SAM), (1, STO)],
    &[(1, UBO), (2, SMP), (2, SAM), (1, STO)],
];
const GENERATE_SPEC: PassSpec = &[(1, UBO), (2, SMP), (5, SAM), (1, STO)];

impl Chain {
    fn add_pass(&mut self, shaders: &Shaders, id: u32, spec: PassSpec) -> Option<usize> {
        let p = Pass::new(&self.ctx, shaders, id, spec)?;
        self.passes.push(p);
        Some(self.passes.len() - 1)
    }

    /// Build the chain for `extent`/`format` (the input format) at `flow_scale`. None when any
    /// object could not be made (everything made so far is freed).
    pub fn new(ctx: Ctx, shaders: &Shaders, extent: vk::Extent2D, format: vk::Format, flow_scale: f32) -> Option<Chain> {
        let mut c = Chain {
            ctx,
            arena: Arena::default(),
            res: Resources::new(flow_scale),
            pool: vk::DescriptorPool::null(),
            passes: Vec::new(),
            frames: [0; 2],
            mip: None,
            ap: [0; ALPHA_STAGES],
            alpha: Vec::new(),
            beta: None,
            gp: [0; GAMMA_STAGES],
            gamma: Vec::new(),
            dp: [0; DELTA_STAGES],
            delta: Vec::new(),
            gen: None,
        };
        c.build(shaders, extent, format, flow_scale)?;
        Some(c)
    }

    fn build(&mut self, shaders: &Shaders, extent: vk::Extent2D, format: vk::Format, flow_scale: f32) -> Option<()> {
        self.pool = create_pool(&self.ctx, FIXED_DESCRIPTOR_SETS + DESCRIPTOR_SETS_PER_SLOT * GENERATION_SLOTS as u32)?;
        let ctx = self.ctx.clone();
        for i in 0..2 {
            self.frames[i] = self.arena.create(&ctx, extent, format)?;
        }
        let mp = self.add_pass(shaders, SHADER_MIPMAPS, MIP_SPEC)?;
        for i in 0..ALPHA_STAGES {
            self.ap[i] = self.add_pass(shaders, ALPHA_SHADERS[i], ALPHA_SPECS[i])?;
        }
        let mut bp = [0; BETA_STAGES];
        for i in 0..BETA_STAGES {
            bp[i] = self.add_pass(shaders, BETA_SHADERS[i], BETA_SPECS[i])?;
        }
        for i in 0..GAMMA_STAGES {
            self.gp[i] = self.add_pass(shaders, GAMMA_SHADERS[i], GAMMA_SPECS[i])?;
        }
        for i in 0..DELTA_STAGES {
            self.dp[i] = self.add_pass(shaders, DELTA_SHADERS[i], DELTA_SPECS[i])?;
        }
        let genp = self.add_pass(shaders, SHADER_GENERATE, GENERATE_SPEC)?;

        let (arena, res, pool, passes) = (&mut self.arena, &mut self.res, self.pool, &self.passes);
        let mip = Mipmaps::new(&ctx, arena, res, pool, passes, mp, self.frames, flow_scale)?;
        for i in 0..MIP_LEVELS {
            let a = Alpha::new(&ctx, arena, res, pool, passes, self.ap, mip.out[i])?;
            self.alpha.push(a);
        }
        let beta = Beta::new(&ctx, arena, res, pool, passes, bp, self.alpha[0].out)?;
        for i in 0..MIP_LEVELS {
            let level = MIP_LEVELS - 1 - i;
            let previous = if i == 0 { None } else { self.gamma.get(i - 1).map(|g| g.out) };
            let g = Gamma::new(&ctx, arena, res, pool, passes, self.gp, self.alpha[level].out, beta.out[level.min(BETA_OUTPUTS - 1)], previous)?;
            self.gamma.push(g);
            if !has_delta(i) {
                continue;
            }
            let index = i - FIRST_DELTA_LEVEL;
            let first = i == FIRST_DELTA_LEVEL;
            let (pg, p1, p2) = if first {
                (None, None, None)
            } else {
                let prev = self.delta.get(index - 1)?;
                (self.gamma.get(i - 1).map(|g| g.out), Some(prev.out1), Some(prev.out2))
            };
            let d = Delta::new(&ctx, arena, res, pool, passes, self.dp, self.alpha[level].out, *beta.out.get(level)?, pg, p1, p2)?;
            self.delta.push(d);
        }
        let last_gamma = self.gamma.last()?.out;
        let last_delta = self.delta.last()?;
        let (d1, d2) = (last_delta.out1, last_delta.out2);
        let gen = Generate::new(&ctx, res, pool, passes, genp, self.frames, last_gamma, d1, d2)?;
        self.mip = Some(mip);
        self.beta = Some(beta);
        self.gen = Some(gen);
        (self.alpha.len() == MIP_LEVELS && self.gamma.len() == MIP_LEVELS && self.delta.len() == DELTA_INSTANCES).then_some(())
    }

    /// The input ring slot frame `fc` is copied into.
    pub fn input(&self, fc: u64) -> Option<&Img> {
        self.arena.get(self.frames[(fc % 2) as usize])
    }
    pub fn input_id(&self, fc: u64) -> ImgId {
        self.frames[(fc % 2) as usize]
    }
    pub fn set_input_layout(&mut self, id: ImgId, layout: vk::ImageLayout) {
        self.arena.set_layout(id, layout);
    }

    /// Everything but `generate` (the whole flow pyramid).
    pub fn dispatch_shared(&mut self, cmd: vk::CommandBuffer, fc: u64) {
        let dev = self.ctx.dev.clone();
        self.res.prepare_dummies(&dev, cmd, &mut self.arena);
        if let Some(m) = &self.mip {
            m.dispatch(&dev, cmd, &mut self.arena, &self.passes, fc);
        }
        for stage in 0..ALPHA_STAGES {
            let mut b = Barriers::default();
            for level in &self.alpha {
                level.push_barriers(&mut b, &mut self.arena, fc, stage);
            }
            b.build(&dev, cmd);
            if let Some(p) = pass(&self.passes, self.ap[stage]) {
                p.bind_pipeline(&dev, cmd);
            }
            for level in &self.alpha {
                level.dispatch_stage(&dev, cmd, &self.arena, &self.passes, self.ap, fc, stage);
            }
        }
        if let Some(b) = &self.beta {
            b.dispatch(&dev, cmd, &mut self.arena, &self.passes, fc);
        }
    }

    pub fn set_target(&mut self, count: usize, generation: usize, target: usize, view: vk::ImageView) {
        let dev = self.ctx.dev.clone();
        if let Some(g) = self.gen.as_mut() {
            g.set_target(&dev, &self.arena, generation_slot(count, generation), target, view);
        }
    }

    pub fn forget_targets(&mut self) {
        if let Some(g) = self.gen.as_mut() {
            g.forget_targets();
        }
    }

    /// Gamma/delta for generated frame `generation` of `count`, then `generate` into `image`.
    #[allow(clippy::too_many_arguments)]
    pub fn dispatch_generation(&mut self, cmd: vk::CommandBuffer, fc: u64, count: usize, generation: usize, target: usize, image: vk::Image, extent: vk::Extent2D) {
        let dev = self.ctx.dev.clone();
        let slot = generation_slot(count, generation);
        const PAIRED_STEPS: usize = if GAMMA_STAGES > DELTA_STAGES { GAMMA_STAGES } else { DELTA_STAGES };
        for i in 0..MIP_LEVELS {
            let Some(g) = self.gamma.get(i) else { continue };
            if !has_delta(i) {
                for step in 0..GAMMA_STAGES {
                    let mut b = Barriers::default();
                    g.push_step_barriers(&mut b, &mut self.arena, fc, step);
                    b.build(&dev, cmd);
                    g.dispatch_step(&dev, cmd, &self.arena, &self.passes, self.gp, fc, slot, step);
                }
                continue;
            }
            let Some(d) = self.delta.get(i - FIRST_DELTA_LEVEL) else { continue };
            for step in 0..PAIRED_STEPS {
                let mut b = Barriers::default();
                if step < GAMMA_STAGES {
                    g.push_step_barriers(&mut b, &mut self.arena, fc, step);
                }
                if step < DELTA_STAGES {
                    d.push_step_barriers(&mut b, &mut self.arena, fc, step);
                }
                b.build(&dev, cmd);
                if step < GAMMA_STAGES {
                    g.dispatch_step(&dev, cmd, &self.arena, &self.passes, self.gp, fc, slot, step);
                }
                if step < DELTA_STAGES {
                    d.dispatch_step(&dev, cmd, &self.arena, &self.passes, self.dp, fc, slot, step);
                }
            }
        }
        if let Some(g) = &self.gen {
            g.dispatch(&dev, cmd, &mut self.arena, &self.passes, fc, slot, target, image, extent);
        }
    }
}

impl Drop for Chain {
    fn drop(&mut self) {
        let dev = self.ctx.dev.clone();
        if self.pool != vk::DescriptorPool::null() {
            // SAFETY: the pool belongs to `dev`; the owner made the device idle before dropping.
            unsafe { dev.destroy_descriptor_pool(self.pool, None) };
            self.pool = vk::DescriptorPool::null();
        }
        for p in self.passes.iter_mut() {
            p.destroy(&dev);
        }
        self.passes.clear();
        self.res.destroy(&dev);
        self.arena.destroy(&dev);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sets_of(spec: PassSpec) -> u32 {
        spec.iter().map(|(n, _)| n).sum()
    }

    #[test]
    fn pool_holds_every_set() {
        // Same count the C++ chain allocates: mipmaps 2, alpha 7x6, beta 7, gamma 7x6x7,
        // delta 3x6x14, generate 6x7x2.
        let sets = 2 + 7 * 6 + 7 + 7 * 6 * 7 + 3 * 6 * 14 + 6 * 7 * 2;
        assert_eq!(sets, 681);
        assert!(sets <= (FIXED_DESCRIPTOR_SETS + DESCRIPTOR_SETS_PER_SLOT * GENERATION_SLOTS as u32) as usize);
    }

    #[test]
    fn binding_counts_match_the_cpp_passes() {
        assert_eq!(sets_of(MIP_SPEC), 10);
        assert_eq!(ALPHA_SPECS.map(sets_of), [3, 3, 4, 5]);
        assert_eq!(BETA_SPECS.map(sets_of), [9, 5, 5, 5, 10]);
        assert_eq!(GAMMA_SPECS.map(sets_of), [11, 6, 5, 5, 8]);
        assert_eq!(DELTA_SPECS.map(sets_of), [11, 6, 5, 5, 8, 10, 3, 3, 3, 6]);
        assert_eq!(sets_of(GENERATE_SPEC), 9);
        assert_eq!(DELTA_INSTANCES, 3);
        assert!((FIRST_DELTA_LEVEL..=LAST_DELTA_LEVEL).all(has_delta));
        assert!(!has_delta(3));
    }

    #[test]
    fn halving_rounds_up() {
        assert_eq!(halve(vk::Extent2D { width: 1919, height: 1080 }), vk::Extent2D { width: 960, height: 540 });
        assert_eq!(halve(vk::Extent2D { width: 1, height: 1 }), vk::Extent2D { width: 1, height: 1 });
    }
}
