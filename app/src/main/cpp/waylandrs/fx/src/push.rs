//! Push-constant blocks, byte-identical to Classic (effects_chain.c:172-177 = VulkanRendererContext.h,
//! hdr_compose.c:21, blend_pass.c:14): `vec4 ndc` first (upscale.vert), the rest fragment data. One
//! 88-byte VERTEX|FRAGMENT range serves every effect pipeline (E6-5).

/// Marker for plain `#[repr(C)]` blocks of f32/u32 with no padding (sizes asserted below).
///
/// # Safety
/// Implementors must be `#[repr(C)]`, contain only `f32`/`u32` fields (or arrays of them), and have
/// no padding bytes, so every byte of a value is initialised.
pub(crate) unsafe trait Pod: Copy {}

pub(crate) fn bytes_of<T: Pod>(v: &T) -> &[u8] {
    // SAFETY: T is Pod (no padding, all bytes initialised); the slice borrows `v` for its lifetime.
    unsafe { std::slice::from_raw_parts((v as *const T).cast::<u8>(), std::mem::size_of::<T>()) }
}

pub(crate) const FULL_NDC: [f32; 4] = [-1.0, -1.0, 1.0, 1.0];

/// SGSR / SGSR HQ / NIS (vp + sharpness): 36 bytes.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcSgsr {
    pub ndc: [f32; 4],
    pub vp: [f32; 4],
    pub edge: f32,
}

/// npu_x2.frag: 32 bytes.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcNpu {
    pub ndc: [f32; 4],
    pub in_size: [f32; 2],
    pub detail_scale: f32,
    pub exact: f32,
}

/// FSR EASU: 88 bytes (the largest block = the push range).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcEasu {
    pub ndc: [f32; 4],
    pub con0: [u32; 4],
    pub con1: [u32; 4],
    pub con2: [u32; 4],
    pub con3: [u32; 4],
    pub out_w: f32,
    pub out_h: f32,
}

/// FSR RCAS / Sharpen: 40 bytes.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcRcas {
    pub ndc: [f32; 4],
    pub con: [u32; 4],
    pub out_w: f32,
    pub out_h: f32,
}

/// fxaa/toon/hdr/crt (res), cas (extra = sharpness), ntsc (extra = frame count), deband (extra =
/// strength): 32 bytes. nis_luma pushes only the first 16 (ndc).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcRes {
    pub ndc: [f32; 4],
    pub res: [f32; 2],
    pub extra: f32,
    pub pad: f32,
}

/// Colour grade: 32 bytes.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcColor {
    pub ndc: [f32; 4],
    pub b: f32,
    pub c: f32,
    pub g: f32,
    pub s: f32,
}

/// hdr_encode.frag: 128 bytes (the Vulkan minimum maxPushConstantsSize, E6-23).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcEncode {
    pub ndc: [f32; 4],
    pub params: [f32; 4],
    pub rects: [[f32; 4]; 6],
}

/// blend.vert: dst rect in NDC, src rect in UV; VERTEX only, 32 bytes.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct PcBlend {
    pub dst: [f32; 4],
    pub src: [f32; 4],
}

// SAFETY: #[repr(C)], f32 fields only, size == field sum (asserted below): no padding.
unsafe impl Pod for PcSgsr {}
// SAFETY: #[repr(C)], f32/u32 fields only, size == field sum (asserted below): no padding.
unsafe impl Pod for PcNpu {}
// SAFETY: as above.
unsafe impl Pod for PcEasu {}
// SAFETY: #[repr(C)], f32/u32 fields only, size == field sum (asserted below): no padding.
unsafe impl Pod for PcRcas {}
// SAFETY: #[repr(C)], f32 fields only, size == field sum (asserted below): no padding.
unsafe impl Pod for PcRes {}
// SAFETY: #[repr(C)], f32 fields only, size == field sum (asserted below): no padding.
unsafe impl Pod for PcColor {}
// SAFETY: #[repr(C)], f32 fields only, size == field sum (asserted below): no padding.
unsafe impl Pod for PcEncode {}
// SAFETY: #[repr(C)], f32 fields only, size == field sum (asserted below): no padding.
unsafe impl Pod for PcBlend {}

const _: () = assert!(std::mem::size_of::<PcSgsr>() == 36);
const _: () = assert!(std::mem::size_of::<PcNpu>() == 32);
const _: () = assert!(std::mem::size_of::<PcEasu>() == 88);
const _: () = assert!(std::mem::size_of::<PcRcas>() == 40);
const _: () = assert!(std::mem::size_of::<PcRes>() == 32);
const _: () = assert!(std::mem::size_of::<PcColor>() == 32);
const _: () = assert!(std::mem::size_of::<PcEncode>() == 128);
const _: () = assert!(std::mem::size_of::<PcBlend>() == 32);

/// The effect pipelines' push range (`PC_MAX_SIZE` = sizeof(pc_easu)).
pub(crate) const PC_MAX_SIZE: u32 = std::mem::size_of::<PcEasu>() as u32;
/// Bytes nis_luma reads (ndc only).
pub(crate) const PC_NDC_SIZE: usize = 16;

fn packf(f: f32) -> u32 {
    f.to_bits()
}

/// ffx_fsr1.h FsrEasuCon exactly as Classic / the X11 renderer pack it (viewport = input size).
pub(crate) fn easu_con(in_w: f32, in_h: f32, out_w: f32, out_h: f32) -> PcEasu {
    PcEasu {
        ndc: FULL_NDC,
        con0: [
            packf(in_w / out_w),
            packf(in_h / out_h),
            packf(0.5 * in_w / out_w - 0.5),
            packf(0.5 * in_h / out_h - 0.5),
        ],
        con1: [packf(1.0 / in_w), packf(1.0 / in_h), packf(1.0 / in_w), packf(-1.0 / in_h)],
        con2: [packf(-1.0 / in_w), packf(2.0 / in_h), packf(1.0 / in_w), packf(2.0 / in_h)],
        con3: [packf(0.0), packf(4.0 / in_h), 0, 0],
        out_w,
        out_h,
    }
}

/// RCAS: con.x = the LINEAR lobe multiplier 0..1 (not FFX's exp2(-stops); E6-6).
pub(crate) fn rcas_con(scale01: f32, out_w: f32, out_h: f32) -> PcRcas {
    PcRcas { ndc: FULL_NDC, con: [packf(scale01), 0, 0, 0], out_w, out_h }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::mem::offset_of;

    #[test]
    fn layouts_match_classic() {
        assert_eq!((offset_of!(PcSgsr, vp), offset_of!(PcSgsr, edge)), (16, 32));
        assert_eq!(
            (offset_of!(PcEasu, con0), offset_of!(PcEasu, con1), offset_of!(PcEasu, con2), offset_of!(PcEasu, con3)),
            (16, 32, 48, 64)
        );
        assert_eq!((offset_of!(PcEasu, out_w), offset_of!(PcEasu, out_h)), (80, 84));
        assert_eq!((offset_of!(PcRcas, con), offset_of!(PcRcas, out_w)), (16, 32));
        assert_eq!((offset_of!(PcRes, res), offset_of!(PcRes, extra)), (16, 24));
        assert_eq!((offset_of!(PcColor, b), offset_of!(PcColor, c), offset_of!(PcColor, g), offset_of!(PcColor, s)), (16, 20, 24, 28));
        assert_eq!((offset_of!(PcEncode, params), offset_of!(PcEncode, rects)), (16, 32));
        assert_eq!(offset_of!(PcBlend, src), 16);
        assert_eq!(PC_MAX_SIZE, 88);
    }

    #[test]
    fn easu_constants() {
        // 1280x720 -> 1920x1080
        let e = easu_con(1280.0, 720.0, 1920.0, 1080.0);
        let f = |u: u32| f32::from_bits(u);
        assert_eq!(f(e.con0[0]), 1280.0f32 / 1920.0);
        assert_eq!(f(e.con0[1]), 720.0f32 / 1080.0);
        assert_eq!(f(e.con0[2]), 0.5f32 * 1280.0 / 1920.0 - 0.5);
        assert_eq!(f(e.con0[3]), 0.5f32 * 720.0 / 1080.0 - 0.5);
        assert_eq!([f(e.con1[0]), f(e.con1[1]), f(e.con1[2]), f(e.con1[3])], [1.0 / 1280.0, 1.0 / 720.0, 1.0 / 1280.0, -1.0 / 720.0]);
        assert_eq!([f(e.con2[0]), f(e.con2[1]), f(e.con2[2]), f(e.con2[3])], [-1.0 / 1280.0, 2.0 / 720.0, 1.0 / 1280.0, 2.0 / 720.0]);
        assert_eq!((f(e.con3[0]), f(e.con3[1]), e.con3[2], e.con3[3]), (0.0, 4.0 / 720.0, 0, 0));
        assert_eq!((e.out_w, e.out_h, e.ndc), (1920.0, 1080.0, FULL_NDC));
    }

    #[test]
    fn rcas_is_linear() {
        let r = rcas_con(0.75, 640.0, 360.0);
        assert_eq!(r.con, [0.75f32.to_bits(), 0, 0, 0]);
        assert_eq!((r.out_w, r.out_h), (640.0, 360.0));
    }

    #[test]
    fn bytes_are_native_fields() {
        let p = PcRes { ndc: FULL_NDC, res: [1920.0, 1080.0], extra: 0.6, pad: 0.0 };
        let b = bytes_of(&p);
        assert_eq!(b.len(), 32);
        assert_eq!(&b[0..4], &(-1.0f32).to_ne_bytes());
        assert_eq!(&b[16..20], &1920.0f32.to_ne_bytes());
        assert_eq!(&b[24..28], &0.6f32.to_ne_bytes());
    }
}
