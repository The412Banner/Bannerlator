//! BC formats and how one copy region of blocks becomes linear texels of the replacement format.
//! The Classic adapter (Pipetto wrapper_bcdec.c) decodes each region as a whole w x h block grid into a
//! w x h buffer; here partial edge blocks are clipped (Classic wrote whole blocks past the buffer end),
//! bufferRowLength / bufferImageHeight, depth slices and array layers are honoured (Classic assumed one
//! tightly packed slice), BC1 RGB formats get alpha 1.0 (Vulkan's BC1 RGB rule; bcdec gives the BC1A
//! texel alpha 0), and BC6H goes to R16G16B16A16_SFLOAT with alpha 1.0 (Classic: R16G16B16_SFLOAT, which
//! Vulkan does not require for sampled images).

use super::decode;
use ash::vk;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    Bc1 { rgb: bool },
    Bc2,
    Bc3,
    Bc4 { signed: bool },
    Bc5 { signed: bool },
    Bc6h { signed: bool },
    Bc7,
}

/// First and last BC VkFormat values (BC1_RGB_UNORM .. BC7_SRGB); bit `f - FIRST` in the masks.
pub const FIRST: i32 = 131;
pub const LAST: i32 = 146;
/// BC1..BC3 end here (Classic's Samsung rule `format <= 138`).
pub const LAST_BC3: i32 = 138;

pub fn bit(f: vk::Format) -> Option<u32> {
    let v = f.as_raw();
    if (FIRST..=LAST).contains(&v) { Some(1 << (v - FIRST)) } else { None }
}

pub fn all_bits() -> u32 {
    (1 << (LAST - FIRST + 1)) - 1
}

pub fn formats() -> impl Iterator<Item = vk::Format> {
    (FIRST..=LAST).map(vk::Format::from_raw)
}

pub fn kind(f: vk::Format) -> Option<Kind> {
    use vk::Format as F;
    Some(match f {
        F::BC1_RGB_UNORM_BLOCK | F::BC1_RGB_SRGB_BLOCK => Kind::Bc1 { rgb: true },
        F::BC1_RGBA_UNORM_BLOCK | F::BC1_RGBA_SRGB_BLOCK => Kind::Bc1 { rgb: false },
        F::BC2_UNORM_BLOCK | F::BC2_SRGB_BLOCK => Kind::Bc2,
        F::BC3_UNORM_BLOCK | F::BC3_SRGB_BLOCK => Kind::Bc3,
        F::BC4_UNORM_BLOCK => Kind::Bc4 { signed: false },
        F::BC4_SNORM_BLOCK => Kind::Bc4 { signed: true },
        F::BC5_UNORM_BLOCK => Kind::Bc5 { signed: false },
        F::BC5_SNORM_BLOCK => Kind::Bc5 { signed: true },
        F::BC6H_UFLOAT_BLOCK => Kind::Bc6h { signed: false },
        F::BC6H_SFLOAT_BLOCK => Kind::Bc6h { signed: true },
        F::BC7_UNORM_BLOCK | F::BC7_SRGB_BLOCK => Kind::Bc7,
        _ => return None,
    })
}

/// The format an emulated BC image / view is created with (Classic get_format_for_bcn, except BC6H).
pub fn decoded_format(f: vk::Format) -> Option<vk::Format> {
    use vk::Format as F;
    Some(match f {
        F::BC1_RGB_SRGB_BLOCK | F::BC1_RGBA_SRGB_BLOCK | F::BC2_SRGB_BLOCK | F::BC3_SRGB_BLOCK | F::BC7_SRGB_BLOCK => {
            F::R8G8B8A8_SRGB
        }
        F::BC1_RGB_UNORM_BLOCK | F::BC1_RGBA_UNORM_BLOCK | F::BC2_UNORM_BLOCK | F::BC3_UNORM_BLOCK | F::BC7_UNORM_BLOCK => {
            F::R8G8B8A8_UNORM
        }
        F::BC4_UNORM_BLOCK => F::R8_UNORM,
        F::BC4_SNORM_BLOCK => F::R8_SNORM,
        F::BC5_UNORM_BLOCK => F::R8G8_UNORM,
        F::BC5_SNORM_BLOCK => F::R8G8_SNORM,
        F::BC6H_UFLOAT_BLOCK | F::BC6H_SFLOAT_BLOCK => F::R16G16B16A16_SFLOAT,
        _ => return None,
    })
}

pub fn block_bytes(k: Kind) -> usize {
    match k {
        Kind::Bc1 { .. } | Kind::Bc4 { .. } => 8,
        _ => 16,
    }
}

/// Bytes per decoded texel in the replacement format.
pub fn texel_bytes(k: Kind) -> usize {
    match k {
        Kind::Bc4 { .. } => 1,
        Kind::Bc5 { .. } => 2,
        Kind::Bc6h { .. } => 8,
        _ => 4,
    }
}

/// One copy region in texels plus where its blocks sit in the source buffer.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Layout {
    pub width: u32,
    pub height: u32,
    /// depth x array layers, laid out one after another in both buffers
    pub slices: u32,
    pub src_row_pitch: usize,
    pub src_slice_pitch: usize,
}

impl Layout {
    /// From a VkBufferImageCopy's extent, row length / image height (0 = tight) and layer count.
    pub fn new(k: Kind, extent: vk::Extent3D, row_length: u32, image_height: u32, layers: u32) -> Layout {
        let rl = if row_length == 0 { extent.width } else { row_length };
        let ih = if image_height == 0 { extent.height } else { image_height };
        let row = (rl.div_ceil(4) as usize) * block_bytes(k);
        Layout {
            width: extent.width,
            height: extent.height,
            slices: extent.depth.max(1) * layers.max(1),
            src_row_pitch: row,
            src_slice_pitch: ih.div_ceil(4) as usize * row,
        }
    }
    pub fn block_cols(&self) -> usize {
        self.width.div_ceil(4) as usize
    }
    pub fn block_rows(&self) -> usize {
        self.height.div_ceil(4) as usize
    }
    /// Source bytes the region reads (from its first block to the end of its last block).
    pub fn src_bytes(&self, k: Kind) -> usize {
        if self.width == 0 || self.height == 0 || self.slices == 0 {
            return 0;
        }
        (self.slices as usize - 1) * self.src_slice_pitch + (self.block_rows() - 1) * self.src_row_pitch + self.block_cols() * block_bytes(k)
    }
    /// Whether the source blocks are one tightly packed run.
    pub fn packed(&self, k: Kind) -> bool {
        self.src_row_pitch == self.block_cols() * block_bytes(k) && self.src_slice_pitch == self.block_rows() * self.src_row_pitch
    }
    pub fn dst_row_bytes(&self, k: Kind) -> usize {
        self.width as usize * texel_bytes(k)
    }
    pub fn dst_bytes(&self, k: Kind) -> usize {
        self.dst_row_bytes(k) * self.height as usize * self.slices as usize
    }
}

const HALF_ONE: u16 = 0x3C00;

/// Decode one block and write its texels that fall inside the region (rows `y0..`, `rows` of them).
fn put_block(k: Kind, src: &[u8], dst_rows: &mut [u8], dst_row_bytes: usize, x0: usize, rows: usize, cols: usize) {
    let tb = texel_bytes(k);
    match k {
        Kind::Bc1 { .. } | Kind::Bc2 | Kind::Bc3 | Kind::Bc7 => {
            let mut b = [0u8; 64];
            match k {
                Kind::Bc1 { .. } => decode::bc1(src, &mut b),
                Kind::Bc2 => decode::bc2(src, &mut b),
                Kind::Bc3 => decode::bc3(src, &mut b),
                _ => decode::bc7(src, &mut b),
            }
            if let Kind::Bc1 { rgb: true } = k {
                for t in 0..16 {
                    b[t * 4 + 3] = 0xFF;
                }
            }
            for r in 0..rows {
                let d = r * dst_row_bytes + x0 * tb;
                dst_rows[d..d + cols * 4].copy_from_slice(&b[r * 16..r * 16 + cols * 4]);
            }
        }
        Kind::Bc4 { signed } => {
            let mut b = [0u8; 16];
            decode::bc4(src, &mut b, signed);
            for r in 0..rows {
                let d = r * dst_row_bytes + x0;
                dst_rows[d..d + cols].copy_from_slice(&b[r * 4..r * 4 + cols]);
            }
        }
        Kind::Bc5 { signed } => {
            let mut b = [0u8; 32];
            decode::bc5(src, &mut b, signed);
            for r in 0..rows {
                let d = r * dst_row_bytes + x0 * 2;
                dst_rows[d..d + cols * 2].copy_from_slice(&b[r * 8..r * 8 + cols * 2]);
            }
        }
        Kind::Bc6h { signed } => {
            let mut b = [0u16; 48];
            decode::bc6h(src, &mut b, signed);
            for r in 0..rows {
                for c in 0..cols {
                    let s = (r * 4 + c) * 3;
                    let d = r * dst_row_bytes + (x0 + c) * 8;
                    let px = [b[s], b[s + 1], b[s + 2], HALF_ONE];
                    for (i, h) in px.iter().enumerate() {
                        dst_rows[d + i * 2..d + i * 2 + 2].copy_from_slice(&h.to_le_bytes());
                    }
                }
            }
        }
    }
}

/// Decode block row `by` of slice `s` into `dst_rows` (its texel rows only).
fn decode_row(k: Kind, src: &[u8], lay: &Layout, s: usize, by: usize, dst_rows: &mut [u8]) {
    let bb = block_bytes(k);
    let drb = lay.dst_row_bytes(k);
    let rows = (lay.height as usize - by * 4).min(4);
    let base = s * lay.src_slice_pitch + by * lay.src_row_pitch;
    for bx in 0..lay.block_cols() {
        let o = base + bx * bb;
        let Some(blk) = src.get(o..o + bb) else { return };
        let cols = (lay.width as usize - bx * 4).min(4);
        put_block(k, blk, dst_rows, drb, bx * 4, rows, cols);
    }
}

/// Classic's thread count: every core when there are at least as many block rows, else 4 for 4+ rows.
pub fn thread_count(block_rows: usize, cores: usize, no_thread: bool) -> usize {
    if no_thread {
        1
    } else if block_rows >= cores.max(1) {
        cores.max(1)
    } else if block_rows >= 4 {
        4
    } else {
        1
    }
}

/// Decode a whole region (`src` starts at its first block) into tightly packed texels in `dst`
/// (`lay.dst_bytes(k)` long), splitting block rows over `threads` threads. Blocks past the end of `src`
/// are left as they are in `dst`.
pub fn decode_region(k: Kind, src: &[u8], lay: &Layout, dst: &mut [u8], threads: usize) {
    let drb = lay.dst_row_bytes(k);
    let h = lay.height as usize;
    let slice_bytes = drb * h;
    if drb == 0 || h == 0 || dst.len() < slice_bytes * lay.slices as usize {
        return;
    }
    let br = lay.block_rows();
    // One mutable chunk per (slice, block row): consecutive, disjoint texel rows.
    let mut jobs: Vec<(usize, usize, &mut [u8])> = Vec::with_capacity(br * lay.slices as usize);
    let mut rest = &mut dst[..slice_bytes * lay.slices as usize];
    for s in 0..lay.slices as usize {
        for by in 0..br {
            let rows = (h - by * 4).min(4);
            let (a, b) = std::mem::take(&mut rest).split_at_mut(rows * drb);
            jobs.push((s, by, a));
            rest = b;
        }
    }
    let n = threads.clamp(1, jobs.len().max(1));
    if n <= 1 {
        for (s, by, d) in jobs {
            decode_row(k, src, lay, s, by, d);
        }
        return;
    }
    let per = jobs.len().div_ceil(n);
    std::thread::scope(|sc| {
        for group in jobs.chunks_mut(per) {
            sc.spawn(move || {
                for (s, by, d) in group.iter_mut() {
                    decode_row(k, src, lay, *s, *by, d);
                }
            });
        }
    });
}

/// f32 -> IEEE half, round to nearest even (for the mark colours only).
pub fn f32_to_half(v: f32) -> u16 {
    let b = v.to_bits();
    let sign = ((b >> 16) & 0x8000) as u16;
    let exp = ((b >> 23) & 0xFF) as i32 - 127 + 15;
    let man = b & 0x7F_FFFF;
    if exp <= 0 {
        return sign;
    }
    if exp >= 31 {
        return sign | 0x7C00;
    }
    let mut h = ((exp as u32) << 10) | (man >> 13);
    let rest = man & 0x1FFF;
    if rest > 0x1000 || (rest == 0x1000 && h & 1 != 0) {
        h += 1;
    }
    sign | h as u16
}

/// Classic WRAPPER_MARK_BCN colours: one texel of the replacement format per BC family.
pub fn mark_texel(f: vk::Format) -> Vec<u8> {
    use vk::Format as F;
    match f {
        F::BC1_RGB_UNORM_BLOCK | F::BC1_RGB_SRGB_BLOCK | F::BC1_RGBA_UNORM_BLOCK | F::BC1_RGBA_SRGB_BLOCK => vec![0xFF, 0xFF, 0, 0xFF],
        F::BC2_UNORM_BLOCK | F::BC2_SRGB_BLOCK => vec![0, 0, 0xFF, 0xFF],
        F::BC3_UNORM_BLOCK | F::BC3_SRGB_BLOCK => vec![0, 0xFF, 0xFF, 0xFF],
        F::BC4_UNORM_BLOCK | F::BC4_SNORM_BLOCK => vec![0xFF],
        F::BC5_UNORM_BLOCK | F::BC5_SNORM_BLOCK => vec![0, 0xFF],
        F::BC6H_UFLOAT_BLOCK | F::BC6H_SFLOAT_BLOCK => {
            // Classic wrote the bytes 0x90 0x40 0xA0 into a half-float texel; here the same purple as halves.
            [0x90 as f32 / 255.0, 0x40 as f32 / 255.0, 0xA0 as f32 / 255.0, 1.0]
                .iter()
                .flat_map(|c| f32_to_half(*c).to_le_bytes())
                .collect()
        }
        _ => vec![0xFF, 0, 0xFF, 0xFF],
    }
}

pub fn fill_mark(f: vk::Format, dst: &mut [u8]) {
    let t = mark_texel(f);
    for c in dst.chunks_exact_mut(t.len()) {
        c.copy_from_slice(&t);
    }
}

/// Hash of the region's compressed bytes (XXH64 seed 0 over the run when it is packed, as Classic did;
/// chained over rows otherwise).
pub fn hash(k: Kind, src: &[u8], lay: &Layout) -> u64 {
    let n = lay.src_bytes(k).min(src.len());
    if lay.packed(k) {
        return decode::xxh64(&src[..n], 0);
    }
    let row = lay.block_cols() * block_bytes(k);
    let mut h = 0u64;
    for s in 0..lay.slices as usize {
        for by in 0..lay.block_rows() {
            let o = s * lay.src_slice_pitch + by * lay.src_row_pitch;
            if let Some(r) = src.get(o..o + row) {
                h = decode::xxh64(r, h);
            }
        }
    }
    h
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn format_tables() {
        assert_eq!(bit(vk::Format::BC1_RGB_UNORM_BLOCK), Some(1));
        assert_eq!(bit(vk::Format::BC7_SRGB_BLOCK), Some(1 << 15));
        assert_eq!(bit(vk::Format::R8G8B8A8_UNORM), None);
        assert_eq!(formats().count(), 16);
        assert!(formats().all(|f| kind(f).is_some() && decoded_format(f).is_some()));
        assert_eq!(decoded_format(vk::Format::BC7_SRGB_BLOCK), Some(vk::Format::R8G8B8A8_SRGB));
        assert_eq!(decoded_format(vk::Format::BC4_SNORM_BLOCK), Some(vk::Format::R8_SNORM));
        assert_eq!(decoded_format(vk::Format::BC6H_SFLOAT_BLOCK), Some(vk::Format::R16G16B16A16_SFLOAT));
        assert_eq!(vk::Format::BC3_SRGB_BLOCK.as_raw(), LAST_BC3);
    }

    #[test]
    fn layouts() {
        let k = Kind::Bc1 { rgb: false };
        let l = Layout::new(k, vk::Extent3D { width: 6, height: 5, depth: 1 }, 0, 0, 2);
        assert_eq!((l.block_cols(), l.block_rows(), l.slices), (2, 2, 2));
        assert_eq!((l.src_row_pitch, l.src_slice_pitch), (16, 32));
        assert_eq!(l.src_bytes(k), 64);
        assert!(l.packed(k));
        assert_eq!(l.dst_bytes(k), 6 * 5 * 4 * 2);
        let l = Layout::new(Kind::Bc7, vk::Extent3D { width: 8, height: 8, depth: 1 }, 16, 12, 1);
        assert_eq!((l.src_row_pitch, l.src_slice_pitch), (64, 192));
        assert!(!l.packed(Kind::Bc7));
        assert_eq!(l.src_bytes(Kind::Bc7), 64 + 32);
    }

    #[test]
    fn threads_like_classic() {
        assert_eq!(thread_count(64, 8, false), 8);
        assert_eq!(thread_count(5, 8, false), 4);
        assert_eq!(thread_count(2, 8, false), 1);
        assert_eq!(thread_count(64, 8, true), 1);
    }

    #[test]
    fn halves() {
        assert_eq!(f32_to_half(1.0), 0x3C00);
        assert_eq!(f32_to_half(0.5), 0x3800);
        assert_eq!(f32_to_half(-2.0), 0xC000);
        assert_eq!(f32_to_half(0.0), 0);
    }
}
