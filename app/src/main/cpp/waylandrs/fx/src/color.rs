//! The data half of banner_color.h: image-description records and the HDR path tags. The protocol
//! side (wp_color_manager_v1, the gate, the 10 s evidence lines) belongs to the compositor; these
//! types are shared so both sides speak the same values.

/// ADataSpace values (NDK <android/data_space.h>) the layer path emits.
pub const ADATASPACE_UNKNOWN: i32 = 0;
/// STANDARD_BT2020 | TRANSFER_ST2084 | RANGE_FULL = 0x09c60000.
pub const ADATASPACE_BT2020_PQ: i32 = 163_971_072;
/// STANDARD_BT2020 | TRANSFER_HLG | RANGE_FULL. Note: the encode pass decodes every HDR pixel as PQ
/// (E6-27); the gate only offers ST 2084.
pub const ADATASPACE_BT2020_HLG: i32 = 168_165_376;

/// SDR reference white inside an HDR picture by default (BT.2408).
pub const DEFAULT_SDR_WHITE_NITS: f32 = 203.0;
/// HDR content peak the tone-map assumes when the description gives none.
pub const DEFAULT_PEAK_NITS: f32 = 1000.0;

/// One image description as the program made it (Classic `struct banner_color`). Immutable: a changed
/// description is a new record with a new identity.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct BannerColor {
    /// The id the `ready` event carried (never 0).
    pub identity: u32,
    /// wp_color_manager_v1 named values.
    pub primaries: u32,
    pub tf: u32,
    /// ADataSpace on a display layer; 0 = none (treated as sRGB).
    pub dataspace: i32,
    /// SMPTE ST 2086: mastering display primaries + luminance.
    pub has_st2086: bool,
    /// CIE 1931 xy.
    pub red: [f32; 2],
    pub green: [f32; 2],
    pub blue: [f32; 2],
    pub white: [f32; 2],
    /// Nits.
    pub max_lum: f32,
    pub min_lum: f32,
    /// CTA-861.3.
    pub has_cta861: bool,
    /// Nits; 0 = not given.
    pub max_cll: f32,
    pub max_fall: f32,
    /// The session log's one-line summary (Classic `char[256]`).
    pub text: String,
}

impl BannerColor {
    /// Any non-zero dataspace = an HDR surface (compositor.c is_hdr_surface).
    pub fn is_hdr(&self) -> bool {
        self.dataspace != ADATASPACE_UNKNOWN
    }

    /// The peak the encode pass tone-maps from (compositor.c:2844-2845): max CLL when given, else
    /// the mastering maximum when ST 2086 is present, else [`DEFAULT_PEAK_NITS`].
    pub fn content_peak_nits(&self) -> f32 {
        if self.max_cll > 0.0 {
            self.max_cll
        } else if self.has_st2086 {
            self.max_lum
        } else {
            DEFAULT_PEAK_NITS
        }
    }
}

/// How a new frame of an HDR-described surface was shown (Classic `enum banner_hdr_path`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(i32)]
pub enum HdrPath {
    /// The game's own gralloc buffer on its display layer, tagged.
    ZeroCopy = 0,
    /// One 8-bit copy of the game's frame on its layer, tagged.
    LayerCopy = 1,
    /// The whole scene composed into one PQ picture on the game layer.
    Composed = 2,
    /// Composed into PQ and presented through an HDR10 swapchain (frame generation).
    Swapchain = 3,
    /// Composed and tone-mapped to SDR - NOT HDR.
    Tonemapped = 4,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn dataspace_values() {
        assert_eq!(ADATASPACE_BT2020_PQ, 0x09c6_0000);
        // STANDARD_BT2020 (6 << 16) | TRANSFER_HLG (8 << 22) | RANGE_FULL (1 << 27)
        assert_eq!(ADATASPACE_BT2020_HLG, (6 << 16) | (8 << 22) | (1 << 27));
        assert_eq!(ADATASPACE_BT2020_PQ, (6 << 16) | (7 << 22) | (1 << 27));
    }

    #[test]
    fn peak_prefers_max_cll() {
        let mut c = BannerColor { dataspace: ADATASPACE_BT2020_PQ, has_st2086: true, max_lum: 4000.0, ..Default::default() };
        assert!(c.is_hdr());
        assert_eq!(c.content_peak_nits(), 4000.0);
        c.max_cll = 1500.0;
        assert_eq!(c.content_peak_nits(), 1500.0);
        assert_eq!(BannerColor::default().content_peak_nits(), 1000.0);
        let st_zero = BannerColor { has_st2086: true, ..Default::default() };
        assert_eq!(st_zero.content_peak_nits(), 0.0, "Classic passes 0; the encode pass then uses 1000");
        assert_eq!(HdrPath::Tonemapped as i32, 4);
    }
}
