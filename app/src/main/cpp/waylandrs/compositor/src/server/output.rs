//! wl_output v4, wp_presentation v2, and the compatibility output globals (zxdg_output_manager_v1,
//! wp_fractional_scale_v1, wl_fixes) behind BANNER_WLRS_COMPAT.

use std::sync::atomic::Ordering::Relaxed;

use wayland_protocols::wp::fractional_scale::v1::server::{
    wp_fractional_scale_manager_v1::{self, WpFractionalScaleManagerV1}, wp_fractional_scale_v1::{self, WpFractionalScaleV1},
};
use wayland_protocols::wp::presentation_time::server::{wp_presentation::{self, WpPresentation}, wp_presentation_feedback::WpPresentationFeedback};
use wayland_protocols::xdg::xdg_output::zv1::server::{
    zxdg_output_manager_v1::{self, ZxdgOutputManagerV1}, zxdg_output_v1::{self, ZxdgOutputV1},
};
use wayland_server::protocol::{wl_fixes::{self, WlFixes}, wl_output::{self, WlOutput}};
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::surface::{Feedback, SurfRef};
use super::Comp;
use crate::cfg;

pub fn init_globals(dh: &DisplayHandle) {
    dh.create_global::<Comp, WlOutput, ()>(4, ());
    dh.create_global::<Comp, WpPresentation, ()>(2, ());
    if cfg::switches().compat_globals {
        dh.create_global::<Comp, ZxdgOutputManagerV1, ()>(3, ());
        dh.create_global::<Comp, WpFractionalScaleManagerV1, ()>(1, ());
        dh.create_global::<Comp, WlFixes, ()>(1, ());
    }
}

fn output_size() -> (i32, i32) {
    let w = cfg::OUTPUT_W.load(Relaxed);
    let h = cfg::OUTPUT_H.load(Relaxed);
    (if w > 0 { w } else { 1920 }, if h > 0 { h } else { 1080 })
}

impl GlobalDispatch<WlOutput, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WlOutput>, _: &(), di: &mut DataInit<'_, Comp>) {
        let o = di.init(r, ());
        o.geometry(0, 0, 340, 190, wl_output::Subpixel::Unknown, "Bannerlator".into(), "Wayland".into(), wl_output::Transform::Normal);
        let (w, h) = output_size();
        let mhz = cfg::OUTPUT_REFRESH_MHZ.load(Relaxed);
        o.mode(wl_output::Mode::Current | wl_output::Mode::Preferred, w, h, if mhz > 0 { mhz } else { 60000 });
        if o.version() >= 4 {
            o.name("Bannerlator-1".into());
            o.description("Bannerlator display".into());
        }
        if o.version() >= 2 {
            o.scale(1);
            o.done();
        }
    }
}

impl Dispatch<WlOutput, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WlOutput, _: wl_output::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

impl GlobalDispatch<WpPresentation, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WpPresentation>, _: &(), di: &mut DataInit<'_, Comp>) {
        let p = di.init(r, ());
        p.clock_id(libc::CLOCK_MONOTONIC as u32);
    }
}

impl Dispatch<WpPresentation, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WpPresentation, req: wp_presentation::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_presentation::Request::Feedback { surface, callback } = req {
            let fb = di.init(callback, ());
            match surface.data::<SurfRef>().and_then(|d| comp.surfaces.get_mut(&d.0)) {
                Some(s) => s.pending_feedback.push(Feedback::Wp(fb)),
                None => fb.discarded(),
            }
        }
    }
}

impl Dispatch<WpPresentationFeedback, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpPresentationFeedback, _: wayland_protocols::wp::presentation_time::server::wp_presentation_feedback::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

// ---- zxdg_output_manager_v1: logical position/size of our one output

impl GlobalDispatch<ZxdgOutputManagerV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<ZxdgOutputManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<ZxdgOutputManagerV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &ZxdgOutputManagerV1, req: zxdg_output_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let zxdg_output_manager_v1::Request::GetXdgOutput { id, .. } = req {
            let xo = di.init(id, ());
            let (w, h) = output_size();
            xo.logical_position(0, 0);
            xo.logical_size(w, h);
            if xo.version() >= 2 {
                xo.name("Bannerlator-1".into());
                xo.description("Bannerlator display".into());
            }
            if xo.version() < 3 {
                xo.done();
            }
        }
    }
}

impl Dispatch<ZxdgOutputV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &ZxdgOutputV1, _: zxdg_output_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

// ---- wp_fractional_scale_v1: always 1.0 (120/120)

impl GlobalDispatch<WpFractionalScaleManagerV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WpFractionalScaleManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<WpFractionalScaleManagerV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpFractionalScaleManagerV1, req: wp_fractional_scale_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_fractional_scale_manager_v1::Request::GetFractionalScale { id, .. } = req {
            let fs = di.init(id, ());
            fs.preferred_scale(120);
        }
    }
}

impl Dispatch<WpFractionalScaleV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpFractionalScaleV1, _: wp_fractional_scale_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

// ---- wl_fixes: destroy_registry

impl GlobalDispatch<WlFixes, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WlFixes>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<WlFixes, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WlFixes, req: wl_fixes::Request, _: &(), dh: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wl_fixes::Request::DestroyRegistry { registry } = req {
            let _ = dh.backend_handle().destroy_object::<Comp>(&registry.id());
        }
    }
}
