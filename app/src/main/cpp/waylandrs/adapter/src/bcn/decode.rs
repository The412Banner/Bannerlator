//! BC1-BC7 block decoders: a Rust port of bcdec v0.97 by Sergii "iOrange" Kudlai
//! (https://github.com/iOrange/bcdec, MIT or Unlicense; used here under MIT, notice in
//! licenses/bcdec-LICENSE.txt), with bcdec's credits to Aras Pranckevicius and Michael Schmidt.
//! Same arithmetic as bcdec built with BCDEC_BC4BC5_PRECISE (as the Classic adapter builds it), so the
//! output is byte-for-byte bcdec's (tests/bcdec_ref compares the two). Each decoder writes one 4x4
//! block into a tightly packed array; `region.rs` places blocks into images.
//!
//! One deliberate difference from the Classic adapter's build of bcdec: bcdec reads the signed BC4/BC5
//! endpoints as `(char)`, and plain `char` is unsigned on AArch64 Android, so the Classic adapter decoded
//! BC4/BC5 SNORM textures wrong on the phone (endpoints 0x80-0xFF read as 128-255). The port reads them as
//! signed, which is bcdec's intent and its x86 output; the reference test builds bcdec with -fsigned-char.
//!
//! Also here: XXH64 (the hash the Classic adapter keys its decoded-texture cache with).

#[inline]
fn u16_at(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}

#[inline]
fn u32_at(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

#[inline]
fn u64_at(b: &[u8], o: usize) -> u64 {
    let mut a = [0u8; 8];
    a.copy_from_slice(&b[o..o + 8]);
    u64::from_le_bytes(a)
}

/// bcdec__color_block: an 8-byte BC1 colour block into 16 RGBA8 texels (64 bytes).
fn color_block(src: &[u8], out: &mut [u8; 64], only_opaque: bool) {
    let c0 = u16_at(src, 0);
    let c1 = u16_at(src, 2);
    let (r0, g0, b0) = (((c0 >> 11) & 0x1F) as u32, ((c0 >> 5) & 0x3F) as u32, (c0 & 0x1F) as u32);
    let (r1, g1, b1) = (((c1 >> 11) & 0x1F) as u32, ((c1 >> 5) & 0x3F) as u32, (c1 & 0x1F) as u32);
    let mut refc = [[0u8; 4]; 4];
    refc[0] = [((r0 * 527 + 23) >> 6) as u8, ((g0 * 259 + 33) >> 6) as u8, ((b0 * 527 + 23) >> 6) as u8, 0xFF];
    refc[1] = [((r1 * 527 + 23) >> 6) as u8, ((g1 * 259 + 33) >> 6) as u8, ((b1 * 527 + 23) >> 6) as u8, 0xFF];
    if c0 > c1 || only_opaque {
        refc[2] = [
            (((2 * r0 + r1) * 351 + 61) >> 7) as u8,
            (((2 * g0 + g1) * 2763 + 1039) >> 11) as u8,
            (((2 * b0 + b1) * 351 + 61) >> 7) as u8,
            0xFF,
        ];
        refc[3] = [
            (((r0 + r1 * 2) * 351 + 61) >> 7) as u8,
            (((g0 + g1 * 2) * 2763 + 1039) >> 11) as u8,
            (((b0 + b1 * 2) * 351 + 61) >> 7) as u8,
            0xFF,
        ];
    } else {
        refc[2] = [
            (((r0 + r1) * 1053 + 125) >> 8) as u8,
            (((g0 + g1) * 4145 + 1019) >> 11) as u8,
            (((b0 + b1) * 1053 + 125) >> 8) as u8,
            0xFF,
        ];
        refc[3] = [0, 0, 0, 0];
    }
    let mut idx = u32_at(src, 4);
    for t in 0..16 {
        out[t * 4..t * 4 + 4].copy_from_slice(&refc[(idx & 3) as usize]);
        idx >>= 2;
    }
}

/// bcdec__sharp_alpha_block (BC2): 4-bit alpha into byte 3 of each RGBA8 texel.
fn sharp_alpha(src: &[u8], out: &mut [u8; 64]) {
    for i in 0..4 {
        let a = u16_at(src, i * 2);
        for j in 0..4 {
            out[(i * 4 + j) * 4 + 3] = (((a >> (4 * j)) & 0x0F) * 17) as u8;
        }
    }
}

/// bcdec__smooth_alpha_block (BC3 alpha, integer interpolation).
fn smooth_alpha(src: &[u8], out: &mut [u8], offset: usize, pixel: usize) {
    let block = u64_at(src, 0);
    let mut a = [0u32; 8];
    a[0] = (block & 0xFF) as u32;
    a[1] = ((block >> 8) & 0xFF) as u32;
    if a[0] > a[1] {
        a[2] = (6 * a[0] + a[1]) / 7;
        a[3] = (5 * a[0] + 2 * a[1]) / 7;
        a[4] = (4 * a[0] + 3 * a[1]) / 7;
        a[5] = (3 * a[0] + 4 * a[1]) / 7;
        a[6] = (2 * a[0] + 5 * a[1]) / 7;
        a[7] = (a[0] + 6 * a[1]) / 7;
    } else {
        a[2] = (4 * a[0] + a[1]) / 5;
        a[3] = (3 * a[0] + 2 * a[1]) / 5;
        a[4] = (2 * a[0] + 3 * a[1]) / 5;
        a[5] = (a[0] + 4 * a[1]) / 5;
        a[6] = 0x00;
        a[7] = 0xFF;
    }
    let mut ind = block >> 16;
    for t in 0..16 {
        out[t * pixel + offset] = a[(ind & 7) as usize] as u8;
        ind >>= 3;
    }
}

/// bcdec__bc4_block (BCDEC_BC4BC5_PRECISE): one channel, unsigned or signed.
fn bc4_block(src: &[u8], out: &mut [u8], offset: usize, pixel: usize, signed: bool) {
    const W4: [i32; 4] = [13107, 26215, 39321, 52429];
    const W6: [i32; 6] = [9363, 18724, 28086, 37450, 46812, 56173];
    let block = u64_at(src, 0);
    let mut a = [0i32; 8];
    if signed {
        a[0] = ((block & 0xFF) as u8 as i8 as i32).max(-127);
        a[1] = (((block >> 8) & 0xFF) as u8 as i8 as i32).max(-127);
    } else {
        a[0] = (block & 0xFF) as i32;
        a[1] = ((block >> 8) & 0xFF) as i32;
    }
    if a[0] > a[1] {
        a[2] = (W6[5] * a[0] + W6[0] * a[1] + 32768) >> 16;
        a[3] = (W6[4] * a[0] + W6[1] * a[1] + 32768) >> 16;
        a[4] = (W6[3] * a[0] + W6[2] * a[1] + 32768) >> 16;
        a[5] = (W6[2] * a[0] + W6[3] * a[1] + 32768) >> 16;
        a[6] = (W6[1] * a[0] + W6[4] * a[1] + 32768) >> 16;
        a[7] = (W6[0] * a[0] + W6[5] * a[1] + 32768) >> 16;
    } else {
        a[2] = (W4[3] * a[0] + W4[0] * a[1] + 32768) >> 16;
        a[3] = (W4[2] * a[0] + W4[1] * a[1] + 32768) >> 16;
        a[4] = (W4[1] * a[0] + W4[2] * a[1] + 32768) >> 16;
        a[5] = (W4[0] * a[0] + W4[3] * a[1] + 32768) >> 16;
        a[6] = if signed { -127 } else { 0 };
        a[7] = if signed { 127 } else { 255 };
    }
    let mut ind = block >> 16;
    for t in 0..16 {
        // (char) / (unsigned char) truncation, as in bcdec.
        out[t * pixel + offset] = a[(ind & 7) as usize] as u8;
        ind >>= 3;
    }
}

pub fn bc1(src: &[u8], out: &mut [u8; 64]) {
    color_block(&src[..8], out, false);
}

pub fn bc2(src: &[u8], out: &mut [u8; 64]) {
    color_block(&src[8..16], out, true);
    sharp_alpha(&src[..8], out);
}

pub fn bc3(src: &[u8], out: &mut [u8; 64]) {
    color_block(&src[8..16], out, true);
    smooth_alpha(&src[..8], out, 3, 4);
}

pub fn bc4(src: &[u8], out: &mut [u8; 16], signed: bool) {
    bc4_block(&src[..8], out, 0, 1, signed);
}

pub fn bc5(src: &[u8], out: &mut [u8; 32], signed: bool) {
    bc4_block(&src[..8], out, 0, 2, signed);
    bc4_block(&src[8..16], out, 1, 2, signed);
}

/// bcdec__bitstream_t: 128 bits read from the low end.
struct Bits {
    low: u64,
    high: u64,
}

impl Bits {
    fn new(src: &[u8]) -> Bits {
        Bits { low: u64_at(src, 0), high: u64_at(src, 8) }
    }
    #[inline]
    fn read(&mut self, n: u32) -> i32 {
        let mask = ((1u64 << n) - 1) & 0xFFFF_FFFF;
        let bits = (self.low & mask) as i32;
        self.low >>= n;
        self.low |= (self.high & mask) << (64 - n);
        self.high >>= n;
        bits
    }
    #[inline]
    fn bit(&mut self) -> i32 {
        self.read(1)
    }
    /// bcdec__bitstream_read_bits_r: n bits, reversed.
    fn read_r(&mut self, n: u32) -> i32 {
        let mut bits = self.read(n);
        let mut r = 0;
        for _ in 0..n {
            r = (r << 1) | (bits & 1);
            bits >>= 1;
        }
        r
    }
}

#[inline]
fn extend_sign(val: i32, bits: i32) -> i32 {
    (((val as u32) << (32 - bits)) as i32) >> (32 - bits)
}

#[inline]
fn transform_inverse(val: i32, a0: i32, bits: i32, signed: bool) -> i32 {
    let v = (val.wrapping_add(a0)) & ((1 << bits) - 1);
    if signed { extend_sign(v, bits) } else { v }
}

fn unquantize(val: i32, bits: i32, signed: bool) -> i32 {
    if !signed {
        if bits >= 15 {
            val
        } else if val == 0 {
            0
        } else if val == (1 << bits) - 1 {
            0xFFFF
        } else {
            ((val << 16) + 0x8000) >> bits
        }
    } else if bits >= 16 {
        val
    } else {
        let (s, v) = if val < 0 { (true, -val) } else { (false, val) };
        let unq = if v == 0 {
            0
        } else if v >= (1 << (bits - 1)) - 1 {
            0x7FFF
        } else {
            ((v << 15) + 0x4000) >> (bits - 1)
        };
        if s { -unq } else { unq }
    }
}

#[inline]
fn interpolate(a: i32, b: i32, weights: &[i32], index: i32) -> i32 {
    let w = weights[index as usize];
    (a * (64 - w) + b * w + 32) >> 6
}

#[inline]
fn finish_unquantize(val: i32, signed: bool) -> u16 {
    if !signed {
        ((val * 31) >> 6) as u16
    } else {
        let v = if val < 0 { -(((-val) * 31) >> 5) } else { (val * 31) >> 5 };
        if v < 0 { (0x8000 | (-v)) as u16 } else { v as u16 }
    }
}

const BC6_BITS: [[i32; 14]; 4] = [
    [10, 7, 11, 11, 11, 9, 8, 8, 8, 6, 10, 11, 12, 16],
    [5, 6, 5, 4, 4, 5, 6, 5, 5, 6, 10, 9, 8, 4],
    [5, 6, 4, 5, 4, 5, 5, 6, 5, 6, 10, 9, 8, 4],
    [5, 6, 4, 4, 5, 5, 5, 5, 6, 6, 10, 9, 8, 4],
];
const W2: [i32; 4] = [0, 21, 43, 64];
const W3: [i32; 8] = [0, 9, 18, 27, 37, 46, 55, 64];
const W4: [i32; 16] = [0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64];

/// bcdec_bc6h_half: 16 RGB texels of half floats (48 values), signed (SFLOAT) or unsigned (UFLOAT).
pub fn bc6h(src: &[u8], out: &mut [u16; 48], signed: bool) {
    let mut bs = Bits::new(src);
    let (mut r, mut g, mut b) = ([0i32; 4], [0i32; 4], [0i32; 4]);
    let mut mode = bs.read(2);
    if mode > 1 {
        mode |= bs.read(3) << 2;
    }
    let mut partition = 0;
    macro_rules! rd {
        ($v:ident[$i:expr], $n:expr) => { $v[$i] |= bs.read($n) };
        ($v:ident[$i:expr], $n:expr, << $s:expr) => { $v[$i] |= bs.read($n) << $s };
        ($v:ident[$i:expr], r $n:expr, << $s:expr) => { $v[$i] |= bs.read_r($n) << $s };
    }
    let m = match mode {
        0b00 => {
            rd!(g[2], 1, << 4); rd!(b[2], 1, << 4); rd!(b[3], 1, << 4);
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10);
            rd!(r[1], 5); rd!(g[3], 1, << 4); rd!(g[2], 4); rd!(g[1], 5); rd!(b[3], 1);
            rd!(g[3], 4); rd!(b[1], 5); rd!(b[3], 1, << 1); rd!(b[2], 4); rd!(r[2], 5);
            rd!(b[3], 1, << 2); rd!(r[3], 5); rd!(b[3], 1, << 3);
            partition = bs.read(5);
            0
        }
        0b01 => {
            rd!(g[2], 1, << 5); rd!(g[3], 1, << 4); rd!(g[3], 1, << 5);
            rd!(r[0], 7); rd!(b[3], 1); rd!(b[3], 1, << 1); rd!(b[2], 1, << 4);
            rd!(g[0], 7); rd!(b[2], 1, << 5); rd!(b[3], 1, << 2); rd!(g[2], 1, << 4);
            rd!(b[0], 7); rd!(b[3], 1, << 3); rd!(b[3], 1, << 5); rd!(b[3], 1, << 4);
            rd!(r[1], 6); rd!(g[2], 4); rd!(g[1], 6); rd!(g[3], 4); rd!(b[1], 6);
            rd!(b[2], 4); rd!(r[2], 6); rd!(r[3], 6);
            partition = bs.read(5);
            1
        }
        0b00010 => {
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10);
            rd!(r[1], 5); rd!(r[0], 1, << 10); rd!(g[2], 4); rd!(g[1], 4); rd!(g[0], 1, << 10);
            rd!(b[3], 1); rd!(g[3], 4); rd!(b[1], 4); rd!(b[0], 1, << 10); rd!(b[3], 1, << 1);
            rd!(b[2], 4); rd!(r[2], 5); rd!(b[3], 1, << 2); rd!(r[3], 5); rd!(b[3], 1, << 3);
            partition = bs.read(5);
            2
        }
        0b00110 => {
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10);
            rd!(r[1], 4); rd!(r[0], 1, << 10); rd!(g[3], 1, << 4); rd!(g[2], 4); rd!(g[1], 5);
            rd!(g[0], 1, << 10); rd!(g[3], 4); rd!(b[1], 4); rd!(b[0], 1, << 10); rd!(b[3], 1, << 1);
            rd!(b[2], 4); rd!(r[2], 4); rd!(b[3], 1); rd!(b[3], 1, << 2); rd!(r[3], 4);
            rd!(g[2], 1, << 4); rd!(b[3], 1, << 3);
            partition = bs.read(5);
            3
        }
        0b01010 => {
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10);
            rd!(r[1], 4); rd!(r[0], 1, << 10); rd!(b[2], 1, << 4); rd!(g[2], 4); rd!(g[1], 4);
            rd!(g[0], 1, << 10); rd!(b[3], 1); rd!(g[3], 4); rd!(b[1], 5); rd!(b[0], 1, << 10);
            rd!(b[2], 4); rd!(r[2], 4); rd!(b[3], 1, << 1); rd!(b[3], 1, << 2); rd!(r[3], 4);
            rd!(b[3], 1, << 4); rd!(b[3], 1, << 3);
            partition = bs.read(5);
            4
        }
        0b01110 => {
            rd!(r[0], 9); rd!(b[2], 1, << 4); rd!(g[0], 9); rd!(g[2], 1, << 4); rd!(b[0], 9);
            rd!(b[3], 1, << 4); rd!(r[1], 5); rd!(g[3], 1, << 4); rd!(g[2], 4); rd!(g[1], 5);
            rd!(b[3], 1); rd!(g[3], 4); rd!(b[1], 5); rd!(b[3], 1, << 1); rd!(b[2], 4);
            rd!(r[2], 5); rd!(b[3], 1, << 2); rd!(r[3], 5); rd!(b[3], 1, << 3);
            partition = bs.read(5);
            5
        }
        0b10010 => {
            rd!(r[0], 8); rd!(g[3], 1, << 4); rd!(b[2], 1, << 4); rd!(g[0], 8); rd!(b[3], 1, << 2);
            rd!(g[2], 1, << 4); rd!(b[0], 8); rd!(b[3], 1, << 3); rd!(b[3], 1, << 4); rd!(r[1], 6);
            rd!(g[2], 4); rd!(g[1], 5); rd!(b[3], 1); rd!(g[3], 4); rd!(b[1], 5);
            rd!(b[3], 1, << 1); rd!(b[2], 4); rd!(r[2], 6); rd!(r[3], 6);
            partition = bs.read(5);
            6
        }
        0b10110 => {
            rd!(r[0], 8); rd!(b[3], 1); rd!(b[2], 1, << 4); rd!(g[0], 8); rd!(g[2], 1, << 5);
            rd!(g[2], 1, << 4); rd!(b[0], 8); rd!(g[3], 1, << 5); rd!(b[3], 1, << 4); rd!(r[1], 5);
            rd!(g[3], 1, << 4); rd!(g[2], 4); rd!(g[1], 6); rd!(g[3], 4); rd!(b[1], 5);
            rd!(b[3], 1, << 1); rd!(b[2], 4); rd!(r[2], 5); rd!(b[3], 1, << 2); rd!(r[3], 5);
            rd!(b[3], 1, << 3);
            partition = bs.read(5);
            7
        }
        0b11010 => {
            rd!(r[0], 8); rd!(b[3], 1, << 1); rd!(b[2], 1, << 4); rd!(g[0], 8); rd!(b[2], 1, << 5);
            rd!(g[2], 1, << 4); rd!(b[0], 8); rd!(b[3], 1, << 5); rd!(b[3], 1, << 4); rd!(r[1], 5);
            rd!(g[3], 1, << 4); rd!(g[2], 4); rd!(g[1], 5); rd!(b[3], 1); rd!(g[3], 4);
            rd!(b[1], 6); rd!(b[2], 4); rd!(r[2], 5); rd!(b[3], 1, << 2); rd!(r[3], 5);
            rd!(b[3], 1, << 3);
            partition = bs.read(5);
            8
        }
        0b11110 => {
            rd!(r[0], 6); rd!(g[3], 1, << 4); rd!(b[3], 1); rd!(b[3], 1, << 1); rd!(b[2], 1, << 4);
            rd!(g[0], 6); rd!(g[2], 1, << 5); rd!(b[2], 1, << 5); rd!(b[3], 1, << 2); rd!(g[2], 1, << 4);
            rd!(b[0], 6); rd!(g[3], 1, << 5); rd!(b[3], 1, << 3); rd!(b[3], 1, << 5); rd!(b[3], 1, << 4);
            rd!(r[1], 6); rd!(g[2], 4); rd!(g[1], 6); rd!(g[3], 4); rd!(b[1], 6);
            rd!(b[2], 4); rd!(r[2], 6); rd!(r[3], 6);
            partition = bs.read(5);
            9
        }
        0b00011 => {
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10); rd!(r[1], 10); rd!(g[1], 10); rd!(b[1], 10);
            10
        }
        0b00111 => {
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10);
            rd!(r[1], 9); rd!(r[0], 1, << 10); rd!(g[1], 9); rd!(g[0], 1, << 10); rd!(b[1], 9); rd!(b[0], 1, << 10);
            11
        }
        0b01011 => {
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10);
            rd!(r[1], 8); rd!(r[0], r 2, << 10); rd!(g[1], 8); rd!(g[0], r 2, << 10); rd!(b[1], 8); rd!(b[0], r 2, << 10);
            12
        }
        0b01111 => {
            rd!(r[0], 10); rd!(g[0], 10); rd!(b[0], 10);
            rd!(r[1], 4); rd!(r[0], r 6, << 10); rd!(g[1], 4); rd!(g[0], r 6, << 10); rd!(b[1], 4); rd!(b[0], r 6, << 10);
            13
        }
        _ => {
            // Reserved modes: all colour channels zero.
            out.fill(0);
            return;
        }
    };
    let num_partitions = if m >= 10 { 0 } else { 1 };
    let bits0 = BC6_BITS[0][m];
    if signed {
        r[0] = extend_sign(r[0], bits0);
        g[0] = extend_sign(g[0], bits0);
        b[0] = extend_sign(b[0], bits0);
    }
    let ends = (num_partitions + 1) * 2;
    if (m != 9 && m != 10) || signed {
        for i in 1..ends {
            r[i] = extend_sign(r[i], BC6_BITS[1][m]);
            g[i] = extend_sign(g[i], BC6_BITS[2][m]);
            b[i] = extend_sign(b[i], BC6_BITS[3][m]);
        }
    }
    if m != 9 && m != 10 {
        for i in 1..ends {
            r[i] = transform_inverse(r[i], r[0], bits0, signed);
            g[i] = transform_inverse(g[i], g[0], bits0, signed);
            b[i] = transform_inverse(b[i], b[0], bits0, signed);
        }
    }
    for i in 0..ends {
        r[i] = unquantize(r[i], bits0, signed);
        g[i] = unquantize(g[i], bits0, signed);
        b[i] = unquantize(b[i], bits0, signed);
    }
    let weights: &[i32] = if m >= 10 { &W4 } else { &W3 };
    for i in 0..4 {
        for j in 0..4 {
            let mut set = if m >= 10 {
                if (i | j) != 0 { 0 } else { 128 }
            } else {
                super::tables::PARTITIONS2[partition as usize][i][j] as i32
            };
            let mut index_bits = if m >= 10 { 4 } else { 3 };
            if set & 0x80 != 0 {
                index_bits -= 1;
            }
            set &= 1;
            let index = bs.read(index_bits);
            let e = (set * 2) as usize;
            let o = (i * 4 + j) * 3;
            out[o] = finish_unquantize(interpolate(r[e], r[e + 1], weights, index), signed);
            out[o + 1] = finish_unquantize(interpolate(g[e], g[e + 1], weights, index), signed);
            out[o + 2] = finish_unquantize(interpolate(b[e], b[e + 1], weights, index), signed);
        }
    }
}

/// bcdec_bc7: 16 RGBA8 texels.
pub fn bc7(src: &[u8], out: &mut [u8; 64]) {
    const BITS: [[i32; 8]; 2] = [[4, 6, 5, 7, 5, 7, 7, 5], [0, 0, 0, 0, 6, 8, 7, 5]];
    const MODE_HAS_PBITS: i32 = 0b1100_1011;
    let mut bs = Bits::new(src);
    let mut mode = 0usize;
    while mode < 8 && bs.bit() == 0 {
        mode += 1;
    }
    if mode >= 8 {
        out.fill(0);
        return;
    }
    let mut partition = 0usize;
    let mut num_partitions = 1usize;
    let mut rotation = 0;
    let mut index_selection = 0;
    if matches!(mode, 0 | 1 | 2 | 3 | 7) {
        num_partitions = if mode == 0 || mode == 2 { 3 } else { 2 };
        partition = bs.read(if mode == 0 { 4 } else { 6 }) as usize;
    }
    let num_endpoints = num_partitions * 2;
    if mode == 4 || mode == 5 {
        rotation = bs.read(2);
        if mode == 4 {
            index_selection = bs.bit();
        }
    }
    let mut ep = [[0i32; 4]; 6];
    for c in 0..3 {
        for e in ep.iter_mut().take(num_endpoints) {
            e[c] = bs.read(BITS[0][mode] as u32);
        }
    }
    if BITS[1][mode] > 0 {
        for e in ep.iter_mut().take(num_endpoints) {
            e[3] = bs.read(BITS[1][mode] as u32);
        }
    }
    if matches!(mode, 0 | 1 | 3 | 6 | 7) {
        for e in ep.iter_mut().take(num_endpoints) {
            for c in e.iter_mut() {
                *c <<= 1;
            }
        }
        if mode == 1 {
            let p0 = bs.bit();
            let p1 = bs.bit();
            for c in 0..3 {
                ep[0][c] |= p0;
                ep[1][c] |= p0;
                ep[2][c] |= p1;
                ep[3][c] |= p1;
            }
        } else if MODE_HAS_PBITS & (1 << mode) != 0 {
            for e in ep.iter_mut().take(num_endpoints) {
                let p = bs.bit();
                for c in e.iter_mut() {
                    *c |= p;
                }
            }
        }
    }
    let pbit = (MODE_HAS_PBITS >> mode) & 1;
    for e in ep.iter_mut().take(num_endpoints) {
        let j = BITS[0][mode] + pbit;
        for c in e.iter_mut().take(3) {
            *c <<= 8 - j;
            *c |= *c >> j;
        }
        let j = BITS[1][mode] + pbit;
        e[3] <<= 8 - j;
        e[3] |= e[3] >> j;
    }
    if BITS[1][mode] == 0 {
        for e in ep.iter_mut().take(num_endpoints) {
            e[3] = 0xFF;
        }
    }
    let index_bits = if mode == 0 || mode == 1 { 3 } else if mode == 6 { 4 } else { 2 };
    let index_bits2 = if mode == 4 { 3 } else if mode == 5 { 2 } else { 0 };
    let weights: &[i32] = match index_bits {
        2 => &W2,
        3 => &W3,
        _ => &W4,
    };
    let weights2: &[i32] = if index_bits2 == 2 { &W2 } else { &W3 };
    let set_of = |i: usize, j: usize| -> i32 {
        match num_partitions {
            1 => {
                if (i | j) != 0 { 0 } else { 128 }
            }
            2 => super::tables::PARTITIONS2[partition][i][j] as i32,
            _ => super::tables::PARTITIONS3[partition][i][j] as i32,
        }
    };
    let mut indices = [[0i32; 4]; 4];
    for (i, row) in indices.iter_mut().enumerate() {
        for (j, v) in row.iter_mut().enumerate() {
            let mut n = index_bits;
            if set_of(i, j) & 0x80 != 0 {
                n -= 1;
            }
            *v = bs.read(n);
        }
    }
    for i in 0..4 {
        for j in 0..4 {
            let s = (set_of(i, j) & 3) as usize;
            let (e0, e1) = (ep[s * 2], ep[s * 2 + 1]);
            let index = indices[i][j];
            let (mut r, mut g, mut b, mut a);
            if index_bits2 == 0 {
                r = interpolate(e0[0], e1[0], weights, index);
                g = interpolate(e0[1], e1[1], weights, index);
                b = interpolate(e0[2], e1[2], weights, index);
                a = interpolate(e0[3], e1[3], weights, index);
            } else {
                let index2 = bs.read(if (i | j) != 0 { index_bits2 } else { index_bits2 - 1 });
                if index_selection == 0 {
                    r = interpolate(e0[0], e1[0], weights, index);
                    g = interpolate(e0[1], e1[1], weights, index);
                    b = interpolate(e0[2], e1[2], weights, index);
                    a = interpolate(e0[3], e1[3], weights2, index2);
                } else {
                    r = interpolate(e0[0], e1[0], weights2, index2);
                    g = interpolate(e0[1], e1[1], weights2, index2);
                    b = interpolate(e0[2], e1[2], weights2, index2);
                    a = interpolate(e0[3], e1[3], weights, index);
                }
            }
            match rotation {
                1 => std::mem::swap(&mut a, &mut r),
                2 => std::mem::swap(&mut a, &mut g),
                3 => std::mem::swap(&mut a, &mut b),
                _ => {}
            }
            let o = (i * 4 + j) * 4;
            out[o] = r as u8;
            out[o + 1] = g as u8;
            out[o + 2] = b as u8;
            out[o + 3] = a as u8;
        }
    }
}

// ---- XXH64 ---------------------------------------------------------------------------------------

const P1: u64 = 0x9E37_79B1_85EB_CA87;
const P2: u64 = 0xC2B2_AE3D_27D4_EB4F;
const P3: u64 = 0x1656_67B1_9E37_79F9;
const P4: u64 = 0x85EB_CA77_C2B2_AE63;
const P5: u64 = 0x27D4_EB2F_1656_67C5;

#[inline]
fn round(acc: u64, v: u64) -> u64 {
    acc.wrapping_add(v.wrapping_mul(P2)).rotate_left(31).wrapping_mul(P1)
}

#[inline]
fn merge(acc: u64, v: u64) -> u64 {
    (acc ^ round(0, v)).wrapping_mul(P1).wrapping_add(P4)
}

/// XXH64 (Yann Collet's xxHash, BSD-2-Clause algorithm; own implementation).
pub fn xxh64(data: &[u8], seed: u64) -> u64 {
    let n = data.len();
    let mut p = 0;
    let mut h = if n >= 32 {
        let mut v = [
            seed.wrapping_add(P1).wrapping_add(P2),
            seed.wrapping_add(P2),
            seed,
            seed.wrapping_sub(P1),
        ];
        while p + 32 <= n {
            for (k, vk) in v.iter_mut().enumerate() {
                *vk = round(*vk, u64_at(data, p + k * 8));
            }
            p += 32;
        }
        let mut h = v[0].rotate_left(1).wrapping_add(v[1].rotate_left(7)).wrapping_add(v[2].rotate_left(12)).wrapping_add(v[3].rotate_left(18));
        for vk in v {
            h = merge(h, vk);
        }
        h
    } else {
        seed.wrapping_add(P5)
    };
    h = h.wrapping_add(n as u64);
    while p + 8 <= n {
        h ^= round(0, u64_at(data, p));
        h = h.rotate_left(27).wrapping_mul(P1).wrapping_add(P4);
        p += 8;
    }
    if p + 4 <= n {
        h ^= (u32_at(data, p) as u64).wrapping_mul(P1);
        h = h.rotate_left(23).wrapping_mul(P2).wrapping_add(P3);
        p += 4;
    }
    while p < n {
        h ^= (data[p] as u64).wrapping_mul(P5);
        h = h.rotate_left(11).wrapping_mul(P1);
        p += 1;
    }
    h ^= h >> 33;
    h = h.wrapping_mul(P2);
    h ^= h >> 29;
    h = h.wrapping_mul(P3);
    h ^= h >> 32;
    h
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn xxh64_vectors() {
        // Reference values from xxh64sum.
        assert_eq!(xxh64(b"", 0), 0xef46_db37_51d8_e999);
        assert_eq!(xxh64(b"abc", 0), 0x44bc_2cf5_ad77_0999);
        assert_eq!(xxh64(&[b'x'; 1000], 0), 0x4cb9_a3b6_9cb7_00e1);
        let v: Vec<u8> = (0..3).flat_map(|_| 0..=255u8).collect();
        assert_eq!(xxh64(&v, 0), 0x8e03_c838_c596_036f);
    }

    /// xorshift64*: deterministic test blocks.
    struct Rng(u64);
    impl Rng {
        fn next(&mut self) -> u64 {
            self.0 ^= self.0 >> 12;
            self.0 ^= self.0 << 25;
            self.0 ^= self.0 >> 27;
            self.0.wrapping_mul(0x2545_F491_4F6C_DD1D)
        }
        fn block(&mut self) -> [u8; 16] {
            let mut b = [0u8; 16];
            b[..8].copy_from_slice(&self.next().to_le_bytes());
            b[8..].copy_from_slice(&self.next().to_le_bytes());
            b
        }
    }

    /// Our decode of one record, in the harness's output layout.
    fn ours(code: u8, b: &[u8; 16]) -> Vec<u8> {
        match code {
            1 | 2 | 3 | 10 => {
                let mut o = [0u8; 64];
                match code {
                    1 => bc1(b, &mut o),
                    2 => bc2(b, &mut o),
                    3 => bc3(b, &mut o),
                    _ => bc7(b, &mut o),
                }
                o.to_vec()
            }
            4 | 5 => {
                let mut o = [0u8; 16];
                bc4(b, &mut o, code == 5);
                o.to_vec()
            }
            6 | 7 => {
                let mut o = [0u8; 32];
                bc5(b, &mut o, code == 7);
                o.to_vec()
            }
            _ => {
                let mut o = [0u16; 48];
                bc6h(b, &mut o, code == 9);
                o.iter().flat_map(|h| h.to_le_bytes()).collect()
            }
        }
    }

    /// Test blocks per format: random ones plus every BC6H mode value and every BC7 mode (incl. reserved).
    fn blocks(code: u8, rng: &mut Rng) -> Vec<[u8; 16]> {
        let mut v: Vec<[u8; 16]> = (0..20_000).map(|_| rng.block()).collect();
        v.push([0; 16]);
        v.push([0xFF; 16]);
        match code {
            1 => {
                // c0 == c1 (punch-through branch) and c0 > c1
                for _ in 0..500 {
                    let mut b = rng.block();
                    b[2] = b[0];
                    b[3] = b[1];
                    v.push(b);
                }
            }
            4 | 5 | 6 | 7 => {
                // endpoints -128 / -127 / 0 / 127 / 255 in both orders
                for e0 in [0x80u8, 0x81, 0x00, 0x7F, 0xFF] {
                    for e1 in [0x80u8, 0x81, 0x00, 0x7F, 0xFF] {
                        let mut b = rng.block();
                        b[0] = e0;
                        b[1] = e1;
                        b[8] = e1;
                        b[9] = e0;
                        v.push(b);
                    }
                }
            }
            8 | 9 => {
                // every value of the 5 mode bits, many times each
                for m in 0..32u8 {
                    for _ in 0..400 {
                        let mut b = rng.block();
                        b[0] = (b[0] & !0x1F) | m;
                        v.push(b);
                    }
                }
            }
            10 => {
                for m in 0..9u32 {
                    for _ in 0..2_000 {
                        let mut b = rng.block();
                        if m < 8 {
                            b[0] = (((b[0] as u32) << (m + 1)) as u8) | (1 << m);
                        } else {
                            b[0] = 0;
                        }
                        v.push(b);
                    }
                }
            }
            _ => {}
        }
        v
    }

    /// Byte-for-byte against bcdec itself (tests/bcdec_ref/bcdec.h, compiled with the host C compiler).
    #[test]
    fn byte_exact_vs_bcdec() {
        use std::io::Write;
        let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/bcdec_ref");
        let tmp = std::env::temp_dir().join(format!("bwl-bcdec-ref-{}", std::process::id()));
        std::fs::create_dir_all(&tmp).unwrap();
        let exe = tmp.join("harness");
        let cc = std::env::var("CC").unwrap_or_else(|_| "cc".into());
        let st = std::process::Command::new(&cc)
            // bcdec reads signed BC4/BC5 endpoints through plain `char`; -fsigned-char gives its intended
            // (x86) meaning on hosts where char is unsigned (AArch64), see the module comment.
            .args(["-O1", "-fsigned-char", "-o"])
            .arg(&exe)
            .arg(format!("{dir}/harness.c"))
            .arg(format!("-I{dir}"))
            .status()
            .unwrap_or_else(|e| panic!("the bcdec reference needs a host C compiler ({cc}): {e}"));
        assert!(st.success(), "compiling the bcdec reference failed");
        let mut rng = Rng(0x9E37_79B9_7F4A_7C15);
        let mut input = Vec::new();
        let mut expect = Vec::new();
        let mut count = [0usize; 11];
        for code in 1..=10u8 {
            for b in blocks(code, &mut rng) {
                input.push(code);
                input.extend_from_slice(&b);
                expect.push((code, b, ours(code, &b)));
                count[code as usize] += 1;
            }
        }
        let mut child = std::process::Command::new(&exe)
            .stdin(std::process::Stdio::piped())
            .stdout(std::process::Stdio::piped())
            .spawn()
            .unwrap();
        let mut stdin = child.stdin.take().unwrap();
        let writer = std::thread::spawn(move || stdin.write_all(&input).unwrap());
        let out = child.wait_with_output().unwrap();
        writer.join().unwrap();
        assert!(out.status.success(), "harness failed");
        let mut at = 0;
        let mut bad = 0;
        for (code, b, mine) in &expect {
            let theirs = &out.stdout[at..at + mine.len()];
            at += mine.len();
            if theirs != mine.as_slice() {
                if bad < 5 {
                    eprintln!("format {code} block {b:02x?}: bcdec {theirs:02x?} ours {mine:02x?}");
                }
                bad += 1;
            }
        }
        assert_eq!(at, out.stdout.len(), "output length");
        let _ = std::fs::remove_dir_all(&tmp);
        assert_eq!(bad, 0, "{bad} blocks differ from bcdec (blocks per format: {:?})", &count[1..]);
    }

    #[test]
    fn bc1_solid_and_punch_through() {
        // c0 = c1 = pure red 565, all indices 0 -> opaque red.
        let blk = [0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0];
        let mut o = [0u8; 64];
        bc1(&blk, &mut o);
        assert_eq!(&o[..4], &[255, 0, 0, 255]);
        // c0 <= c1, index 3 -> transparent black.
        let blk = [0x00, 0x00, 0x1F, 0x00, 0xFF, 0xFF, 0xFF, 0xFF];
        bc1(&blk, &mut o);
        assert_eq!(&o[60..64], &[0, 0, 0, 0]);
    }
}
