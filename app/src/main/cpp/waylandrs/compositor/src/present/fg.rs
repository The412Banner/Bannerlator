//! Frame generation on the copy path (bwl_framegen): Classic render_impl step 12-16. The copy-path ring
//! keeps at most two frames on the GPU, which is the engines' limit.

use ash::vk;

use super::Presenter;

impl Presenter {
    #[cfg(feature = "framegen")]
    fn fg_mut(&mut self) -> Option<&mut bwl_framegen::FrameGen> {
        match &mut self.dev {
            super::vk::DevState::Up(d) => d.fg.as_mut(),
            _ => None,
        }
    }

    pub fn fg_active(&mut self) -> bool {
        #[cfg(feature = "framegen")]
        {
            self.fg_mut().map(|f| f.active()).unwrap_or(false)
        }
        #[cfg(not(feature = "framegen"))]
        {
            false
        }
    }

    pub(crate) fn fg_extra_images(&mut self) -> u32 {
        #[cfg(feature = "framegen")]
        {
            self.fg_mut().map(|f| f.extra_images()).unwrap_or(0)
        }
        #[cfg(not(feature = "framegen"))]
        {
            0
        }
    }

    pub(crate) fn fg_note_acquire(&mut self, wait_ns: i64) {
        #[cfg(feature = "framegen")]
        if let Some(f) = self.fg_mut() {
            f.note_acquire(wait_ns);
        }
        #[cfg(not(feature = "framegen"))]
        let _ = wait_ns;
    }

    pub(crate) fn fg_presented(&mut self, generated: u32) {
        #[cfg(feature = "framegen")]
        if let Some(f) = self.fg_mut() {
            f.presented(generated);
        }
        #[cfg(not(feature = "framegen"))]
        let _ = generated;
    }

    /// Run the engine on the composed frame `image` (GENERAL); the generated frames, oldest first.
    pub(crate) fn fg_run(&mut self, cmd: vk::CommandBuffer, image: vk::Image, w: i32, h: i32) -> Vec<(vk::Image, i32, i32)> {
        #[cfg(feature = "framegen")]
        {
            let Some(f) = self.fg_mut() else { return Vec::new() };
            let input = bwl_framegen::RunInput { image, width: w.max(0) as u32, height: h.max(0) as u32, format: vk::Format::R8G8B8A8_UNORM,
                                                 consumer: bwl_framegen::Consumer::Transfer };
            let out = f.run(cmd, &input, None);
            (0..out.generated as usize).filter_map(|k| out.image(k).map(|i| (i, out.width as i32, out.height as i32))).collect()
        }
        #[cfg(not(feature = "framegen"))]
        {
            let _ = (cmd, image, w, h);
            Vec::new()
        }
    }
}
