//! Small globals: xdg_toplevel_icon_v1 (Classic stub), and behind BANNER_WLRS_COMPAT: wp_pointer_warp_v1,
//! wp_single_pixel_buffer_v1, wp_alpha_modifier_v1, wp_content_type_v1; wp_cursor_shape_v1 only with
//! BANNER_WLRS_CURSOR_SHAPE=1 as well.

use wayland_protocols::wp::alpha_modifier::v1::server::{
    wp_alpha_modifier_surface_v1::{self, WpAlphaModifierSurfaceV1}, wp_alpha_modifier_v1::{self, WpAlphaModifierV1},
};
use wayland_protocols::wp::content_type::v1::server::{
    wp_content_type_manager_v1::{self, WpContentTypeManagerV1}, wp_content_type_v1::{self, WpContentTypeV1},
};
use wayland_protocols::wp::cursor_shape::v1::server::{
    wp_cursor_shape_device_v1::{self, WpCursorShapeDeviceV1}, wp_cursor_shape_manager_v1::{self, WpCursorShapeManagerV1},
};
use wayland_protocols::wp::pointer_warp::v1::server::wp_pointer_warp_v1::{self, WpPointerWarpV1};
use wayland_protocols::wp::single_pixel_buffer::v1::server::wp_single_pixel_buffer_manager_v1::{self, WpSinglePixelBufferManagerV1};
use wayland_protocols::xdg::toplevel_icon::v1::server::{
    xdg_toplevel_icon_manager_v1::{self, XdgToplevelIconManagerV1}, xdg_toplevel_icon_v1::{self, XdgToplevelIconV1},
};
use wayland_server::backend::ClientId;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource, WEnum};

use super::surface::{BufData, Sid, SurfRef};
use super::Comp;
use crate::cfg;

pub fn init_globals(dh: &DisplayHandle) {
    dh.create_global::<Comp, XdgToplevelIconManagerV1, ()>(1, ());
    if !cfg::switches().compat_globals {
        return;
    }
    // Off by default: Classic never offered cursor-shape, so Wine sends every cursor as an image with
    // wl_pointer.set_cursor and the app's cursor overlay shows the real Windows cursors. With this global
    // Wine names its system cursors instead and sends no image; the shapes below stand in for them.
    if cfg::switches().cursor_shape {
        dh.create_global::<Comp, WpCursorShapeManagerV1, ()>(1, ());
    }
    dh.create_global::<Comp, WpPointerWarpV1, ()>(1, ());
    dh.create_global::<Comp, WpSinglePixelBufferManagerV1, ()>(1, ());
    dh.create_global::<Comp, WpAlphaModifierV1, ()>(1, ());
    dh.create_global::<Comp, WpContentTypeManagerV1, ()>(1, ());
}

macro_rules! simple_global {
    ($t:ty) => {
        impl GlobalDispatch<$t, ()> for Comp {
            fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<$t>, _: &(), di: &mut DataInit<'_, Comp>) {
                di.init(r, ());
            }
        }
    };
}

// ---- xdg_toplevel_icon_v1: accepted and dropped; `done` at bind, no icon_size.
impl GlobalDispatch<XdgToplevelIconManagerV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<XdgToplevelIconManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        let m = di.init(r, ());
        m.done();
    }
}
impl Dispatch<XdgToplevelIconManagerV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &XdgToplevelIconManagerV1, req: xdg_toplevel_icon_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let xdg_toplevel_icon_manager_v1::Request::CreateIcon { id } = req {
            di.init(id, ());
        }
    }
}
impl Dispatch<XdgToplevelIconV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &XdgToplevelIconV1, _: xdg_toplevel_icon_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

// ---- wp_cursor_shape_v1 (BANNER_WLRS_CURSOR_SHAPE=1): named shapes reach the app's cursor overlay as
// built-in images (shape_image).
simple_global!(WpCursorShapeManagerV1);
impl Dispatch<WpCursorShapeManagerV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpCursorShapeManagerV1, req: wp_cursor_shape_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            wp_cursor_shape_manager_v1::Request::GetPointer { cursor_shape_device, .. } => {
                di.init(cursor_shape_device, ());
            }
            wp_cursor_shape_manager_v1::Request::GetTabletToolV2 { cursor_shape_device, .. } => {
                di.init(cursor_shape_device, ());
            }
            _ => {}
        }
    }
}
impl Dispatch<WpCursorShapeDeviceV1, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WpCursorShapeDeviceV1, req: wp_cursor_shape_device_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wp_cursor_shape_device_v1::Request::SetShape { shape, .. } = req {
            let v = match shape {
                WEnum::Value(s) => s as u32,
                WEnum::Unknown(v) => v,
            };
            super::seat::cursor_set_shape(comp, v);
        }
    }
}

/// A cursor image for the app's overlay: ARGB8888 (premultiplied, like wl_shm cursors) and its hotspot.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CursorImage {
    pub px: Vec<u32>,
    pub w: i32,
    pub h: i32,
    pub hx: i32,
    pub hy: i32,
}

const BLACK: u32 = 0xff00_0000;
const WHITE: u32 = 0xffff_ffff;

/// `B` black, `W` white, `.` clear; `outline` adds a 1-pixel black edge around every non-clear pixel
/// (the art then needs a free row/column on each side).
fn ascii(rows: &[&str], outline: bool) -> (Vec<u32>, i32, i32) {
    let h = rows.len() as i32;
    let w = rows.iter().map(|r| r.len()).max().unwrap_or(0) as i32;
    let at = |x: i32, y: i32| -> u8 {
        if x < 0 || y < 0 || x >= w || y >= h {
            return b'.';
        }
        rows[y as usize].as_bytes().get(x as usize).copied().unwrap_or(b'.')
    };
    rasterise(w, h, outline, |x, y| match at(x, y) {
        b'W' => Some(WHITE),
        b'B' => Some(BLACK),
        _ => None,
    })
}

/// Pixel (x, y) of a shape: Some(colour) inside it, None outside; with `outline`, outside pixels next to
/// the shape (8-neighbourhood) turn black.
fn rasterise(w: i32, h: i32, outline: bool, inside: impl Fn(i32, i32) -> Option<u32>) -> (Vec<u32>, i32, i32) {
    let mut px = Vec::with_capacity((w * h).max(0) as usize);
    for y in 0..h {
        for x in 0..w {
            let v = match inside(x, y) {
                Some(c) => c,
                None if outline && (-1..=1).any(|dy| (-1..=1).any(|dx| (dx, dy) != (0, 0) && inside(x + dx, y + dy).is_some())) => BLACK,
                None => 0,
            };
            px.push(v);
        }
    }
    (px, w, h)
}

/// A double arrow along u (|u| <= 10 from the centre): 3-pixel shaft, 9-pixel heads.
fn double_arrow(u: f32, v: f32) -> bool {
    let (du, dv) = (u.abs(), v.abs());
    (du <= 6.0 && dv <= 1.0) || (du >= 6.0 && du <= 10.0 && dv <= 10.0 - du)
}

fn image(t: (Vec<u32>, i32, i32), hx: i32, hy: i32) -> CursorImage {
    CursorImage { px: t.0, w: t.1, h: t.2, hx, hy }
}

/// The overlay image for a wp_cursor_shape_v1 shape: the common Windows system cursors Wine names
/// (IDC_ARROW, IBEAM, WAIT, CROSS, HAND, NO, SIZEALL and the four SIZE double arrows) get their own
/// image; every other shape is the arrow.
pub fn shape_image(shape: u32) -> CursorImage {
    match shape {
        4 | 16 | 17 => image(ascii(&HAND, true), 5, 1),
        6 => image(rasterise(13, 21, true, |x, y| {
            let (dx, dy) = ((x - 6).abs(), (y - 10).abs());
            let bar = (1..=2).contains(&y) || (18..=19).contains(&y);
            let glass = (3..=17).contains(&y) && dx <= dy * 5 / 7;
            ((bar && (1..=11).contains(&x)) || glass).then_some(WHITE)
        }), 6, 10),
        7 | 8 => image(rasterise(19, 19, true, |x, y| {
            let (dx, dy) = ((x - 9).abs(), (y - 9).abs());
            (((x == 9 && (1..=17).contains(&y)) || (y == 9 && (1..=17).contains(&x))) && dx.max(dy) >= 2).then_some(WHITE)
        }), 9, 9),
        9 => image(rasterise(9, 19, true, |x, y| {
            ((x == 4 && (1..=17).contains(&y)) || ((y == 1 || y == 17) && (2..=6).contains(&x))).then_some(WHITE)
        }), 4, 9),
        10 => image(rasterise(19, 9, true, |x, y| {
            ((y == 4 && (1..=17).contains(&x)) || ((x == 1 || x == 17) && (2..=6).contains(&y))).then_some(WHITE)
        }), 9, 4),
        13 | 32 | 36 => image(rasterise(23, 23, true, |x, y| {
            let (u, v) = ((x - 11) as f32, (y - 11) as f32);
            (double_arrow(u, v) || double_arrow(v, u)).then_some(WHITE)
        }), 11, 11),
        14 | 15 => image(rasterise(19, 19, true, |x, y| {
            let (u, v) = ((x - 9) as f32, (y - 9) as f32);
            let r = (u * u + v * v).sqrt();
            ((6.0..=8.0).contains(&r) || (r < 6.5 && (u - v).abs() <= 1.0)).then_some(WHITE)
        }), 9, 9),
        18 | 25 | 26 | 30 => image(rasterise(23, 11, true, |x, y| double_arrow((x - 11) as f32, (y - 5) as f32).then_some(WHITE)), 11, 5),
        19 | 22 | 27 | 31 => image(rasterise(11, 23, true, |x, y| double_arrow((y - 11) as f32, (x - 5) as f32).then_some(WHITE)), 5, 11),
        20 | 24 | 28 | 21 | 23 | 29 => {
            // NE-SW (28) runs from top right to bottom left; NW-SE (29) from top left to bottom right.
            let nwse = matches!(shape, 21 | 23 | 29);
            image(rasterise(19, 19, true, |x, y| {
                let (dx, dy) = ((x - 9) as f32, (y - 9) as f32);
                let (u, v) = if nwse { (dx + dy, dy - dx) } else { (dx - dy, dx + dy) };
                double_arrow(u * std::f32::consts::FRAC_1_SQRT_2, v * std::f32::consts::FRAC_1_SQRT_2).then_some(WHITE)
            }), 9, 9)
        }
        _ => image(ascii(&ARROW, false), 0, 0),
    }
}

/// A 12x19 white arrow with a black outline (hotspot at its tip).
const ARROW: [&str; 19] = [
    "B...........", "BB..........", "BWB.........", "BWWB........", "BWWWB.......", "BWWWWB......",
    "BWWWWWB.....", "BWWWWWWB....", "BWWWWWWWB...", "BWWWWWWWWB..", "BWWWWWWWWWB.", "BWWWWWWBBBBB",
    "BWWWBWWB....", "BWWBBWWB....", "BWB..BWWB...", "BB...BWWB...", "B.....BWWB..", "......BWWB..",
    ".......BB...",
];

/// A pointing hand (IDC_HAND), outlined at runtime; hotspot at the finger tip.
const HAND: [&str; 20] = [
    "..................", ".....WW...........", "....WWWW..........", "....WWWW..........", "....WWWW..........",
    "....WWWW..........", "....WWWWBWW.......", "....WWWWBWWBWW....", "....WWWWBWWBWWBW..", "..WW.WWWBWWBWWBWW.",
    ".WWWWWWWWWWWWWWWW.", ".WWWWWWWWWWWWWWWW.", "..WWWWWWWWWWWWWWW.", "...WWWWWWWWWWWWWW.", "...WWWWWWWWWWWWWW.",
    "....WWWWWWWWWWWW..", "....WWWWWWWWWWWW..", ".....WWWWWWWWWW...", ".....WWWWWWWWWW...", "..................",
];

// ---- wp_pointer_warp_v1
simple_global!(WpPointerWarpV1);
impl Dispatch<WpPointerWarpV1, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WpPointerWarpV1, req: wp_pointer_warp_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wp_pointer_warp_v1::Request::WarpPointer { surface, x, y, .. } = req {
            if let Some(sid) = surface.data::<SurfRef>().map(|d| d.0).filter(|s| comp.surfaces.contains_key(s)) {
                super::seat::warp(comp, sid, x, y);
            }
        }
    }
}

// ---- wp_single_pixel_buffer_v1: a 1x1 buffer shown through the surface's viewport.
simple_global!(WpSinglePixelBufferManagerV1);
impl Dispatch<WpSinglePixelBufferManagerV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpSinglePixelBufferManagerV1, req: wp_single_pixel_buffer_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_single_pixel_buffer_manager_v1::Request::CreateU32RgbaBuffer { id, r, g, b, a } = req {
            di.init(id, BufData::SinglePixel([r, g, b, a]));
        }
    }
}

/// Show a single-pixel buffer: one BGRA texel (premultiplied, 8 bits per channel).
pub fn take_single_pixel(comp: &mut Comp, sid: Sid, px: [u32; 4]) {
    let to8 = |v: u32| (v >> 24) as u8;
    let texel = [to8(px[2]), to8(px[1]), to8(px[0]), to8(px[3])];
    let old = comp.surfaces.get_mut(&sid).and_then(|s| s.shm_img.take());
    if let Some(i) = old {
        comp.present.image_destroy(i);
    }
    let img = comp.present.create_shm(1, 1);
    if let Some(i) = img {
        comp.present.upload_shm(i, &texel, 4);
    }
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.shm_img = img;
        s.buf_w = 1;
        s.buf_h = 1;
        s.buf_alpha = texel[3] != 0xff;
        s.has_content = img.is_some();
    }
}

// ---- wp_alpha_modifier_v1
simple_global!(WpAlphaModifierV1);
impl Dispatch<WpAlphaModifierV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpAlphaModifierV1, req: wp_alpha_modifier_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_alpha_modifier_v1::Request::GetSurface { id, surface } = req {
            di.init(id, SurfRef(surface.data::<SurfRef>().map(|d| d.0).unwrap_or(0)));
        }
    }
}
impl Dispatch<WpAlphaModifierSurfaceV1, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WpAlphaModifierSurfaceV1, req: wp_alpha_modifier_surface_v1::Request, d: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wp_alpha_modifier_surface_v1::Request::SetMultiplier { factor } = req {
            if let Some(s) = comp.surfaces.get_mut(&d.0) {
                s.alpha_mult = factor;
            }
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, _: &WpAlphaModifierSurfaceV1, d: &SurfRef) {
        if let Some(s) = comp.surfaces.get_mut(&d.0) {
            s.alpha_mult = u32::MAX;
        }
    }
}

// ---- wp_content_type_v1: accepted (games say "game"; nothing changes here yet).
simple_global!(WpContentTypeManagerV1);
impl Dispatch<WpContentTypeManagerV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpContentTypeManagerV1, req: wp_content_type_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_content_type_manager_v1::Request::GetSurfaceContentType { id, .. } = req {
            di.init(id, ());
        }
    }
}
impl Dispatch<WpContentTypeV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpContentTypeV1, _: wp_content_type_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

#[cfg(test)]
mod tests {
    use super::{shape_image, BLACK, WHITE};

    #[test]
    fn every_shape_is_a_valid_overlay_image() {
        for shape in 0..=40u32 {
            let i = shape_image(shape);
            assert_eq!(i.px.len(), (i.w * i.h) as usize, "shape {shape}");
            assert!(i.w > 0 && i.h > 0 && i.w * i.h <= 128 * 128, "shape {shape}: size {}x{}", i.w, i.h);
            assert!(i.hx >= 0 && i.hy >= 0 && i.hx < i.w && i.hy < i.h, "shape {shape}: hotspot inside");
            assert!(i.px.iter().all(|p| *p == 0 || *p == BLACK || *p == WHITE), "shape {shape}: opaque or clear only (premultiplied)");
            assert!(i.px.iter().any(|p| *p == WHITE), "shape {shape}: something visible");
        }
    }

    #[test]
    fn common_windows_cursors_get_their_own_image() {
        let arrow = shape_image(1);
        assert_eq!((arrow.w, arrow.h, arrow.hx, arrow.hy), (12, 19, 0, 0), "IDC_ARROW: hotspot at the tip");
        // text (IDC_IBEAM), pointer (IDC_HAND), wait, crosshair, not-allowed, move and the 4 resize arrows
        let own = [9u32, 4, 6, 8, 15, 13, 26, 27, 28, 29];
        for s in own {
            assert_ne!(shape_image(s), arrow, "shape {s} must not be the arrow");
        }
        for (a, b) in [(26u32, 27u32), (28, 29), (9, 10)] {
            assert_ne!(shape_image(a), shape_image(b), "shapes {a} and {b} differ");
        }
        // resize groups share one image
        for (a, b) in [(18u32, 26u32), (25, 26), (30, 26), (19, 27), (22, 27), (31, 27), (20, 28), (24, 28), (21, 29), (23, 29), (32, 13), (14, 15)] {
            assert_eq!(shape_image(a), shape_image(b), "shape {a} uses the image of {b}");
        }
        // the I-beam's hotspot sits on its stem, the hand's on its finger tip
        for s in [9u32, 4] {
            let i = shape_image(s);
            assert_eq!(i.px[(i.hy * i.w + i.hx) as usize], WHITE, "shape {s}: hotspot on the drawn part");
        }
        // shapes without an own image fall back to the arrow (help, context menu, zoom, ...)
        for s in [0u32, 2, 3, 5, 11, 12, 33, 34, 35, 99] {
            assert_eq!(shape_image(s), arrow, "shape {s}");
        }
    }
}
