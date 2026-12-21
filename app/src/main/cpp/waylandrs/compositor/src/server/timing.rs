//! wp_fifo_v1 and wp_commit_timing_v1 (BANNER_WLRS_FIFO): commits that wait for a FIFO barrier or a
//! target time are held as snapshots and applied by the vsync loop, one barrier per refresh. Mesa-main
//! WSI clients (our Wayland Turnip) use these instead of pacing on frame callbacks.

use std::collections::{HashMap, VecDeque};

use wayland_protocols::wp::commit_timing::v1::server::{
    wp_commit_timer_v1::{self, WpCommitTimerV1}, wp_commit_timing_manager_v1::{self, WpCommitTimingManagerV1},
};
use wayland_protocols::wp::fifo::v1::server::{wp_fifo_manager_v1::{self, WpFifoManagerV1}, wp_fifo_v1::{self, WpFifoV1}};
use wayland_server::backend::ClientId;
use wayland_server::protocol::wl_buffer::WlBuffer;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::surface::{self, PendingSnap, Sid, SurfRef};
use super::Comp;
use crate::cfg;
use crate::host::Vsync;
use crate::reactor::Tmr;

struct Held {
    snap: PendingSnap,
    set_barrier: bool,
    wait_barrier: bool,
    target_ns: u64,
}

#[derive(Default)]
struct SurfTiming {
    fifo: Option<WpFifoV1>,
    timer: Option<WpCommitTimerV1>,
    pend_set_barrier: bool,
    pend_wait_barrier: bool,
    pend_target_ns: u64,
    barrier: bool,
    queue: VecDeque<Held>,
}

#[derive(Default)]
pub struct TimingState {
    surfaces: HashMap<Sid, SurfTiming>,
}

pub fn init_globals(dh: &DisplayHandle) {
    if !cfg::switches().fifo_timing {
        return;
    }
    dh.create_global::<Comp, WpFifoManagerV1, ()>(1, ());
    dh.create_global::<Comp, WpCommitTimingManagerV1, ()>(1, ());
}

fn next_present_ns(comp: &Comp) -> u64 {
    let now = bwl_common::time::now_ns();
    let v = comp.last_vsync;
    if v.expected_present_ns as u64 > now {
        v.expected_present_ns as u64
    } else {
        now + comp.refresh_ns.max(1) as u64
    }
}

/// Called first in wl_surface.commit: false = the commit was queued (barrier or target time ahead).
pub fn commit_allowed(comp: &mut Comp, sid: Sid) -> bool {
    let next = next_present_ns(comp);
    let half = (comp.refresh_ns.max(1) / 2) as u64;
    let Some(st) = comp.timing.surfaces.get_mut(&sid) else { return true };
    let set_barrier = std::mem::take(&mut st.pend_set_barrier);
    let wait = std::mem::take(&mut st.pend_wait_barrier);
    let target = std::mem::take(&mut st.pend_target_ns);
    let hold = !st.queue.is_empty() || (wait && st.barrier) || (target > 0 && target > next + half);
    if !hold {
        if set_barrier {
            st.barrier = true;
        }
        return true;
    }
    let Some(s) = comp.surfaces.get_mut(&sid) else { return true };
    let snap = surface::take_pending(s);
    if let Some(st) = comp.timing.surfaces.get_mut(&sid) {
        st.queue.push_back(Held { snap, set_barrier, wait_barrier: wait, target_ns: target });
    }
    if target > 0 {
        comp.reactor.set_timer(Tmr::Timing, target.saturating_sub(half));
    }
    false
}

pub fn committed(_comp: &mut Comp, _sid: Sid) {}

fn apply_ready(comp: &mut Comp) {
    let next = next_present_ns(comp);
    let half = (comp.refresh_ns.max(1) / 2) as u64;
    let sids: Vec<Sid> = comp.timing.surfaces.keys().copied().collect();
    let mut earliest: Option<u64> = None;
    for sid in sids {
        loop {
            let ready = {
                let Some(st) = comp.timing.surfaces.get_mut(&sid) else { break };
                let Some(h) = st.queue.front() else { break };
                if h.wait_barrier && st.barrier {
                    break;
                }
                if h.target_ns > 0 && h.target_ns > next + half {
                    earliest = Some(earliest.map_or(h.target_ns, |e| e.min(h.target_ns)));
                    break;
                }
                let Some(h) = st.queue.pop_front() else { break };
                if h.set_barrier {
                    st.barrier = true;
                }
                h
            };
            let Some(s) = comp.surfaces.get_mut(&sid) else { break };
            let newer = surface::take_pending(s);
            surface::put_pending(s, ready.snap);
            surface::apply_commit(comp, sid);
            if let Some(s) = comp.surfaces.get_mut(&sid) {
                surface::put_pending(s, newer);
            }
            if comp.timing.surfaces.get(&sid).map(|st| st.barrier).unwrap_or(false) {
                break;
            }
        }
    }
    if let Some(t) = earliest {
        comp.reactor.set_timer(Tmr::Timing, t.saturating_sub(half));
    }
}

/// One refresh: every FIFO barrier set before it clears, then held commits apply in order.
pub fn on_vsync(comp: &mut Comp, _v: &Vsync) {
    if comp.timing.surfaces.is_empty() {
        return;
    }
    for st in comp.timing.surfaces.values_mut() {
        st.barrier = false;
    }
    apply_ready(comp);
}

pub fn on_timer(comp: &mut Comp) {
    apply_ready(comp);
}

pub fn surface_gone(comp: &mut Comp, sid: Sid) {
    if let Some(st) = comp.timing.surfaces.remove(&sid) {
        for h in st.queue {
            surface::drop_snap(comp, h.snap);
        }
    }
}

pub fn buffer_gone(comp: &mut Comp, b: &WlBuffer) {
    for st in comp.timing.surfaces.values_mut() {
        for h in st.queue.iter_mut() {
            if h.snap.buffer.as_ref() == Some(b) {
                h.snap.buffer = None;
            }
        }
    }
}

macro_rules! simple_global_timing {
    ($t:ty) => {
        impl GlobalDispatch<$t, ()> for Comp {
            fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<$t>, _: &(), di: &mut DataInit<'_, Comp>) {
                di.init(r, ());
            }
        }
    };
}
simple_global_timing!(WpFifoManagerV1);
simple_global_timing!(WpCommitTimingManagerV1);



impl Dispatch<WpFifoManagerV1, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, r: &WpFifoManagerV1, req: wp_fifo_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_fifo_manager_v1::Request::GetFifo { id, surface } = req {
            let sid = surface.data::<SurfRef>().map(|d| d.0).unwrap_or(0);
            let exists = comp.timing.surfaces.get(&sid).map(|s| s.fifo.is_some()).unwrap_or(false);
            let f = di.init(id, SurfRef(if exists { 0 } else { sid }));
            if exists {
                r.post_error(wp_fifo_manager_v1::Error::AlreadyExists, "the surface already has a fifo object");
                return;
            }
            comp.timing.surfaces.entry(sid).or_default().fifo = Some(f);
        }
    }
}

impl Dispatch<WpFifoV1, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WpFifoV1, req: wp_fifo_v1::Request, d: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let Some(st) = comp.timing.surfaces.get_mut(&d.0) else { return };
        match req {
            wp_fifo_v1::Request::SetBarrier => st.pend_set_barrier = true,
            wp_fifo_v1::Request::WaitBarrier => st.pend_wait_barrier = true,
            _ => {}
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WpFifoV1, d: &SurfRef) {
        if let Some(st) = comp.timing.surfaces.get_mut(&d.0) {
            if st.fifo.as_ref() == Some(r) {
                st.fifo = None;
                st.pend_set_barrier = false;
                st.pend_wait_barrier = false;
            }
        }
    }
}

impl Dispatch<WpCommitTimingManagerV1, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, r: &WpCommitTimingManagerV1, req: wp_commit_timing_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_commit_timing_manager_v1::Request::GetTimer { id, surface } = req {
            let sid = surface.data::<SurfRef>().map(|d| d.0).unwrap_or(0);
            let exists = comp.timing.surfaces.get(&sid).map(|s| s.timer.is_some()).unwrap_or(false);
            let t = di.init(id, SurfRef(if exists { 0 } else { sid }));
            if exists {
                r.post_error(wp_commit_timing_manager_v1::Error::CommitTimerExists, "the surface already has a commit timer");
                return;
            }
            comp.timing.surfaces.entry(sid).or_default().timer = Some(t);
        }
    }
}

impl Dispatch<WpCommitTimerV1, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, r: &WpCommitTimerV1, req: wp_commit_timer_v1::Request, d: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wp_commit_timer_v1::Request::SetTimestamp { tv_sec_hi, tv_sec_lo, tv_nsec } = req {
            if tv_nsec >= 1_000_000_000 {
                r.post_error(wp_commit_timer_v1::Error::InvalidTimestamp, "tv_nsec out of range");
                return;
            }
            let Some(st) = comp.timing.surfaces.get_mut(&d.0) else { return };
            if st.pend_target_ns != 0 {
                r.post_error(wp_commit_timer_v1::Error::TimestampExists, "a timestamp is already set for this commit");
                return;
            }
            let sec = ((tv_sec_hi as u64) << 32) | tv_sec_lo as u64;
            st.pend_target_ns = sec.saturating_mul(1_000_000_000).saturating_add(tv_nsec as u64).max(1);
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WpCommitTimerV1, d: &SurfRef) {
        if let Some(st) = comp.timing.surfaces.get_mut(&d.0) {
            if st.timer.as_ref() == Some(r) {
                st.timer = None;
                st.pend_target_ns = 0;
            }
        }
    }
}
