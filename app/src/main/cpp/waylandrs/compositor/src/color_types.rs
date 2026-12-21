//! The colour description a surface's frames carry (Classic banner_color.h), shared by the colour
//! management module and the present side.

pub const ADATASPACE_UNKNOWN: i32 = 0;
pub const ADATASPACE_BT2020_PQ: i32 = 163_971_072;
pub const ADATASPACE_BT2020_HLG: i32 = 168_165_376;

/// Immutable: a changed description is a new record with a new identity.
#[derive(Debug, Clone, Default)]
pub struct BannerColor {
    /// The id the `ready` event carried, never 0.
    pub identity: u32,
    /// wp_color_manager_v1 named primaries / transfer function.
    pub primaries: u32,
    pub tf: u32,
    /// ADataSpace on a display layer; 0 = none (sRGB).
    pub dataspace: i32,
    pub has_st2086: bool,
    pub red: [f32; 2],
    pub green: [f32; 2],
    pub blue: [f32; 2],
    pub white: [f32; 2],
    pub max_lum: f32,
    pub min_lum: f32,
    pub has_cta861: bool,
    pub max_cll: f32,
    pub max_fall: f32,
    pub text: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HdrPath {
    ZeroCopy = 0,
    LayerCopy = 1,
    Composed = 2,
    Swapchain = 3,
    Tonemapped = 4,
}
