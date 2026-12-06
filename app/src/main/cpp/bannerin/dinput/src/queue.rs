//! The buffered-data queue, ported from proton-wine dlls/dinput/device.c (queue_event, the
//! DIPROP_BUFFERSIZE handling and dinput_device_GetDeviceData; LGPL-2.1-or-later, see format.rs):
//! a ring of min(buffer size, 1024) entries with one always empty, new events dropped (and the
//! overflow flag set) once it is full, DI_BUFFEROVERFLOW reported only to DirectInput 8.

use alloc::vec::Vec;

use crate::guid::*;

/// DIDEVICEOBJECTDATA, laid out like the platform's (uAppData is a UINT_PTR).
#[repr(C)]
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct ObjData {
    pub ofs: u32,
    pub data: u32,
    pub time: u32,
    pub seq: u32,
    pub app_data: usize,
}

/// sizeof(DIDEVICEOBJECTDATA_DX3): the four DWORDs without uAppData.
pub const DX3_SIZE: u32 = 16;
pub const INFINITE: u32 = 0xffff_ffff;

#[derive(Clone, Debug, Default)]
pub struct Queue {
    buf: Vec<ObjData>,
    head: usize,
    tail: usize,
    overflow: bool,
    pub buffersize: u32,
}

impl Queue {
    /// queue_len (0 = not buffered).
    pub fn len_cap(&self) -> usize {
        self.buf.len()
    }

    /// DIPROP_BUFFERSIZE: a new, empty ring.
    pub fn set_buffer_size(&mut self, n: u32) {
        self.buffersize = n;
        let len = n.min(1024) as usize;
        self.buf.clear();
        self.buf.resize(len, ObjData::default());
        self.head = 0;
        self.tail = 0;
        self.overflow = false;
    }

    /// Drop everything queued (a mode switch: the other path's events are stale).
    pub fn clear(&mut self) {
        self.head = 0;
        self.tail = 0;
        self.overflow = false;
    }

    pub fn pending(&self) -> usize {
        let len = self.buf.len();
        if len == 0 {
            return 0;
        }
        (self.head + len - self.tail) % len
    }

    /// queue_event for an object whose user-format entry is active (`active` = type != 0).
    pub fn push(&mut self, ev: ObjData, active: bool) {
        let len = self.buf.len();
        if len == 0 || self.overflow || !active {
            return;
        }
        let next = (self.head + 1) % len;
        if next == self.tail {
            self.overflow = true;
            return;
        }
        self.buf[self.head] = ev;
        self.head = next;
    }

    /// The part of GetDeviceData after the checks (the caller made them: buffered, acquired,
    /// `size` >= DX3_SIZE). Up to *count events (INFINITE = all) go to `out` (None = count only),
    /// `size` bytes each; *count becomes the number taken; DIGDD_PEEK leaves them queued.
    pub fn get(&mut self, size: u32, out: Option<&mut [u8]>, count: &mut u32, flags: u32, version: u32) -> HResult {
        let qlen = self.buf.len();
        if qlen == 0 {
            return DI_OK;
        }
        let mut len = self.pending();
        if *count != INFINITE && len > *count as usize {
            len = *count as usize;
        }
        if let Some(out) = out {
            let sz = size as usize;
            let item = core::mem::size_of::<ObjData>();
            for i in 0..len {
                let e = self.buf[(self.tail + i) % qlen];
                // SAFETY: ObjData is plain old data; reading its bytes is always valid.
                let bytes = unsafe { core::slice::from_raw_parts(&e as *const ObjData as *const u8, item) };
                if let Some(dst) = out.get_mut(sz * i..sz * i + sz) {
                    let n = sz.min(item);
                    dst[..n].copy_from_slice(&bytes[..n]);
                    dst[n..].fill(0);
                }
            }
        }
        *count = len as u32;
        let ret = if self.overflow && version == 0x0800 { DI_BUFFEROVERFLOW } else { DI_OK };
        if flags & DIGDD_PEEK == 0 {
            self.tail = (self.tail + len) % qlen;
            self.overflow = false;
        }
        ret
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn ev(n: u32) -> ObjData {
        ObjData { ofs: n, data: n * 10, time: 1, seq: n, app_data: usize::MAX }
    }

    #[test]
    fn ring_keeps_one_slot_free_and_flags_overflow_for_v8_only() {
        let mut q = Queue::default();
        q.set_buffer_size(4);
        for n in 0..5 {
            q.push(ev(n), true);
        }
        assert_eq!(q.pending(), 3, "4 entries hold 3 events");
        let sz = core::mem::size_of::<ObjData>() as u32;
        let mut buf = vec![0u8; 3 * sz as usize];
        let mut count = INFINITE;
        assert_eq!(q.get(sz, Some(&mut buf), &mut count, DIGDD_PEEK, 0x0800), DI_BUFFEROVERFLOW);
        assert_eq!(count, 3);
        assert_eq!(q.pending(), 3, "peek leaves them");
        let mut count = INFINITE;
        assert_eq!(q.get(sz, None, &mut count, 0, 0x0700), DI_OK, "no overflow code before DirectInput 8");
        assert_eq!((count, q.pending()), (3, 0));
        q.push(ev(9), true);
        assert_eq!(q.pending(), 1, "overflow cleared by the read");
    }

    #[test]
    fn inactive_objects_and_unbuffered_queue_take_nothing() {
        let mut q = Queue::default();
        q.push(ev(1), true);
        assert_eq!(q.pending(), 0);
        q.set_buffer_size(2000);
        assert_eq!(q.len_cap(), 1024);
        q.push(ev(1), false);
        assert_eq!(q.pending(), 0);
    }

    #[test]
    fn dx3_size_copies_without_app_data() {
        let mut q = Queue::default();
        q.set_buffer_size(8);
        q.push(ev(2), true);
        let mut buf = vec![0xAAu8; 16];
        let mut count = 1;
        q.get(DX3_SIZE, Some(&mut buf), &mut count, 0, 0x0500);
        assert_eq!(&buf[0..8], &[2, 0, 0, 0, 20, 0, 0, 0]);
    }
}
