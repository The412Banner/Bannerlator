//! banner_desktop_v1 (v2): Wine's virtual desktop surface, window positions, z-order and graphics tag.
//! Classic compositor.c:2188-2252.

use bwl_proto::server::banner_desktop::banner_desktop_v1::{self, BannerDesktopV1};
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::surface::{Role, SurfRef};
use super::{xdg, Comp};
use crate::slog;

pub fn init_globals(dh: &DisplayHandle) {
    dh.create_global::<Comp, BannerDesktopV1, ()>(2, ());
}

impl GlobalDispatch<BannerDesktopV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<BannerDesktopV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<BannerDesktopV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &BannerDesktopV1, req: banner_desktop_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        match req {
            banner_desktop_v1::Request::SetDesktop { surface } => {
                let Some(sid) = surface.data::<SurfRef>().map(|d| d.0) else { return };
                let Some(s) = comp.surfaces.get_mut(&sid) else { return };
                if s.role != Role::None && s.role != Role::Desktop {
                    return;
                }
                s.role = Role::Desktop;
                comp.desktop = Some(sid);
                slog!("desktop", "Windows virtual desktop created by {}", comp.client_name(&client.id()));
                comp.schedule_render();
            }
            banner_desktop_v1::Request::SetWindow { surface, hwnd, x, y } => {
                let Some(sid) = surface.data::<SurfRef>().map(|d| d.0) else { return };
                let Some(s) = comp.surfaces.get(&sid) else { return };
                if s.placed && (s.x != x || s.y != y) && s.mapped && slog::budget() {
                    let name = comp.describe(sid);
                    slog!("window", "moved {} to {},{}", name, x, y);
                }
                let Some(s) = comp.surfaces.get_mut(&sid) else { return };
                s.hwnd = hwnd;
                s.x = x;
                s.y = y;
                s.placed = true;
                if s.mapped {
                    xdg::apply_zorder(comp);
                }
                comp.schedule_render();
            }
            banner_desktop_v1::Request::SetZorder { hwnds } => {
                comp.zorder = hwnds.chunks_exact(4).map(|c| u32::from_ne_bytes([c[0], c[1], c[2], c[3]])).collect();
                xdg::apply_zorder(comp);
                comp.schedule_render();
            }
            banner_desktop_v1::Request::SetApi { surface, api } => {
                let Some(sid) = surface.data::<SurfRef>().map(|d| d.0) else { return };
                let api: String = {
                    let mut a = api;
                    while a.len() > 15 {
                        a.pop();
                    }
                    a
                };
                let Some(s) = comp.surfaces.get_mut(&sid) else { return };
                if s.gfx_api == api {
                    return;
                }
                s.gfx_api = api.clone();
                let w = super::surface::hud_window_of(comp, sid);
                if w != sid {
                    if let Some(ws) = comp.surfaces.get_mut(&w) {
                        ws.gfx_api = api.clone();
                    }
                }
                let name = comp.describe(sid);
                slog!("vulkan", "{} draws with {} (graphics tag)", name, if api.is_empty() { "nothing" } else { &api });
                if comp.hud_surface == Some(sid) || comp.hud_surface == Some(w) {
                    crate::jni::up::game_api(&api);
                }
            }
            _ => {}
        }
    }
}
