//! Wine's DirectInput value scaling, ported line for line from proton-wine dlls/dinput/joystick_hid.c
//! (scale_value, scale_axis_value, sign_extend; copyright 2021 Rémi Bernon for CodeWeavers,
//! LGPL-2.1-or-later) and MulDiv from dlls/kernelbase/main.c, so a value read here is the value
//! Wine's own DirectInput reports for the same HID report. C's 32-bit wrap-around (LONG / ULONG
//! arithmetic, `1 << 32` on a 32-bit shift) is reproduced with wrapping operations.

/// The per-object properties scaling uses (Wine's `struct object_properties`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct ObjProps {
    pub bit_size: u32,
    pub logical_min: i32,
    pub logical_max: i32,
    pub range_min: i32,
    pub range_max: i32,
    pub deadzone: i32,
    pub saturation: i32,
}

/// Windows MulDiv (Wine dlls/kernelbase/main.c): a * b / c in 64 bits, rounded half away from
/// zero, -1 on a zero divisor or a result outside [-2147483647, 2147483647].
pub fn mul_div(a: i32, b: i32, c: i32) -> i32 {
    if c == 0 {
        return -1;
    }
    let (mut a, mut c) = (a as i64, c as i64);
    if c < 0 {
        a = -a;
        c = -c;
    }
    let b = b as i64;
    let ret = if (a < 0 && b < 0) || (a >= 0 && b >= 0) { (a * b + c / 2) / c } else { (a * b - c / 2) / c };
    if !(-2147483647..=2147483647).contains(&ret) {
        return -1;
    }
    ret as i32
}

/// C `round(n / 2.0)` for an integer n (half away from zero), as a LONG.
pub fn round_half(n: i32) -> i32 {
    let n = n as i64;
    (if n >= 0 { (n + 1) / 2 } else { (n - 1) / 2 }) as i32
}

/// Wine's `sign_extend` (UINT sign = 1 << (bit_size - 1)).
pub fn sign_extend(value: u32, p: &ObjProps) -> i32 {
    let sign = 1u32.wrapping_shl(p.bit_size.wrapping_sub(1));
    if sign <= 1 || p.logical_min >= 0 {
        return value as i32;
    }
    value.wrapping_sub((value & sign).wrapping_shl(1)) as i32
}

/// Wine's `scale_value` (POVs and other non-axis values).
pub fn scale_value(value: u32, p: &ObjProps) -> i32 {
    let tmp = sign_extend(value, p);
    let (log_min, log_max, phy_min, phy_max) = (p.logical_min, p.logical_max, p.range_min, p.range_max);
    if log_min > tmp || log_max < tmp {
        return -1; // invalid / null value
    }
    phy_min.wrapping_add(mul_div(tmp.wrapping_sub(log_min), phy_max.wrapping_sub(phy_min), log_max.wrapping_sub(log_min)))
}

/// Wine's `scale_axis_value` (axes: dead zone and saturation around the centre).
pub fn scale_axis_value(value: u32, p: &ObjProps) -> i32 {
    let mut tmp = sign_extend(value, p);
    let bit_max = 1u32.wrapping_shl(p.bit_size).wrapping_sub(1);
    let (mut log_min, mut log_max, mut phy_min, mut phy_max) = (p.logical_min, p.logical_max, p.range_min, p.range_max);
    // xinput HID gamepad have bogus logical value range, let's use the bit range instead
    if log_min == 0 && log_max == -1 {
        log_max = bit_max as i32;
    }

    let phy_ctr = if phy_min == 0 { phy_max >> 1 } else { round_half(phy_min.wrapping_add(phy_max)) };
    let log_ctr = if log_min == 0 { log_max >> 1 } else { round_half(log_min.wrapping_add(log_max)) };

    tmp = tmp.wrapping_sub(log_ctr);
    if tmp <= 0 {
        log_max = mul_div(log_min.wrapping_sub(log_ctr), p.deadzone, 10000);
        log_min = mul_div(log_min.wrapping_sub(log_ctr), p.saturation, 10000);
        phy_max = phy_ctr;
    } else {
        log_min = mul_div(log_max.wrapping_sub(log_ctr), p.deadzone, 10000);
        log_max = mul_div(log_max.wrapping_sub(log_ctr), p.saturation, 10000);
        phy_min = phy_ctr;
    }

    if tmp <= log_min {
        return phy_min;
    }
    if tmp >= log_max {
        return phy_max;
    }
    phy_min.wrapping_add(mul_div(tmp.wrapping_sub(log_min), phy_max.wrapping_sub(phy_min), log_max.wrapping_sub(log_min)))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn axis(bits: u32, lmin: i32, lmax: i32) -> ObjProps {
        ObjProps { bit_size: bits, logical_min: lmin, logical_max: lmax, range_min: 0, range_max: 65535, deadzone: 0, saturation: 10000 }
    }

    #[test]
    fn mul_div_rounds_like_windows() {
        assert_eq!(mul_div(1, 1, 2), 1);
        assert_eq!(mul_div(-1, 1, 2), -1);
        assert_eq!(mul_div(3, 5, 0), -1);
        assert_eq!(mul_div(7, 3, -2), -11); // -21/2 = -10.5 -> -11
        assert_eq!(mul_div(i32::MAX, 2, 1), -1);
        assert_eq!(mul_div(32768, 32767, 32768), 32767);
    }

    #[test]
    fn round_half_is_c_round() {
        assert_eq!(round_half(-1), -1);
        assert_eq!(round_half(1), 1);
        assert_eq!(round_half(65535), 32768);
        assert_eq!(round_half(-65535), -32768);
        assert_eq!(round_half(0), 0);
    }

    #[test]
    fn signed_stick_axis_like_wine() {
        // logical -32768..32767 over 0..65535: log_ctr = round(-0.5) = -1
        let p = axis(32, -32768, 32767);
        assert_eq!(scale_axis_value(-32768i32 as u32, &p), 0);
        assert_eq!(scale_axis_value(-1i32 as u32, &p), 32767);
        assert_eq!(scale_axis_value(0, &p), 32768);
        assert_eq!(scale_axis_value(32767, &p), 65535);
        let mut dz = p;
        dz.deadzone = 1000;
        assert_eq!(scale_axis_value(3000, &dz), 32767, "inside the dead zone");
        assert_eq!(scale_axis_value(-3000i32 as u32, &dz), 32767);
    }

    #[test]
    fn trigger_axis_and_bogus_xinput_range() {
        let t = axis(32, 0, 32767);
        assert_eq!(scale_axis_value(0, &t), 0);
        assert_eq!(scale_axis_value(32767, &t), 65535);
        let xi = axis(16, 0, -1);
        assert_eq!(scale_axis_value(0, &xi), 0);
        assert_eq!(scale_axis_value(65535, &xi), 65535);
        assert_eq!(scale_axis_value(32767, &xi), 32767);
    }

    #[test]
    fn pov_like_wine() {
        let p = ObjProps { bit_size: 4, logical_min: 1, logical_max: 8, range_min: 0, range_max: 31500, deadzone: 0, saturation: 10000 };
        assert_eq!(scale_value(0, &p), -1);
        assert_eq!(scale_value(1, &p), 0);
        assert_eq!(scale_value(3, &p), 9000);
        assert_eq!(scale_value(8, &p), 31500);
    }
}
