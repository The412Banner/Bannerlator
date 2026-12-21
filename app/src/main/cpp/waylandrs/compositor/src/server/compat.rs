//! Small globals: xdg_toplevel_icon_v1 (Classic stub), and behind BANNER_WLRS_COMPAT: wp_cursor_shape_v1,
//! wp_pointer_warp_v1, wp_single_pixel_buffer_v1, wp_alpha_modifier_v1, wp_content_type_v1.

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
    dh.create_global::<Comp, WpCursorShapeManagerV1, ()>(1, ());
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

// ---- wp_cursor_shape_v1: named shapes reach the app's cursor overlay as a built-in arrow.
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

/// A 12x19 white arrow with a black outline, ARGB8888 (premultiplied, like wl_shm cursors).
pub fn arrow_image(_shape: u32) -> (Vec<u32>, i32, i32) {
    const ROWS: [&str; 19] = [
        "B...........", "BB..........", "BWB.........", "BWWB........", "BWWWB.......", "BWWWWB......",
        "BWWWWWB.....", "BWWWWWWB....", "BWWWWWWWB...", "BWWWWWWWWB..", "BWWWWWWWWWB.", "BWWWWWWBBBBB",
        "BWWWBWWB....", "BWWBBWWB....", "BWB..BWWB...", "BB...BWWB...", "B.....BWWB..", "......BWWB..",
        ".......BB...",
    ];
    let mut px = Vec::with_capacity(12 * 19);
    for r in ROWS {
        for c in r.chars() {
            px.push(match c {
                'B' => 0xff00_0000,
                'W' => 0xffff_ffff,
                _ => 0,
            });
        }
    }
    (px, 12, 19)
}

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
