//! Source 2 → UE5 coordinate conversion.
//!
//! | | Source 2 (CS2) | UE5 |
//! |---|---|---|
//! | Unit | inch | cm |
//! | Axes | X forward, Y **left**, Z up (right-handed) | X forward, Y **right**, Z up (left-handed) |
//! | Yaw | counter-clockwise seen from above | clockwise seen from above |
//! | Pitch | positive = looking **down** | positive = looking **up** |
//!
//! Mirroring the Y axis turns one into the other, which flips the sign of
//! both yaw and pitch.

/// 1 Source unit (inch) in centimetres.
pub const INCH_TO_CM: f32 = 2.54;

/// Position (or any direction/velocity vector) from Source units to UE cm.
pub fn vector(v: [f32; 3]) -> [f32; 3] {
    [v[0] * INCH_TO_CM, -v[1] * INCH_TO_CM, v[2] * INCH_TO_CM]
}

/// Source yaw (degrees) → UE yaw, in (-180, 180].
pub fn yaw(deg: f32) -> f32 {
    normalize(-normalize(deg))
}

/// Source pitch (degrees) → UE pitch, in (-180, 180].
///
/// Demos store pitch either as -89..89 or wrapped to 0..360 (350 = 10° up);
/// both are handled.
pub fn pitch(deg: f32) -> f32 {
    normalize(-normalize(deg))
}

/// Wraps an angle into (-180, 180].
pub fn normalize(deg: f32) -> f32 {
    let mut a = deg % 360.0;
    if a > 180.0 {
        a -= 360.0;
    } else if a <= -180.0 {
        a += 360.0;
    }
    a
}

#[cfg(test)]
mod tests {
    use super::*;

    fn close(a: f32, b: f32) -> bool {
        (a - b).abs() < 1e-4
    }

    #[test]
    fn vector_scales_and_mirrors_y() {
        assert_eq!(vector([1.0, 1.0, 1.0]), [2.54, -2.54, 2.54]);
    }

    #[test]
    fn yaw_flips_direction() {
        // Source yaw 90 faces +Y (left); in UE left is -Y, i.e. yaw -90.
        assert!(close(yaw(90.0), -90.0));
        assert!(close(yaw(0.0), 0.0));
        assert!(close(yaw(270.0), 90.0));
        assert!(close(yaw(180.0), 180.0));
    }

    #[test]
    fn pitch_flips_sign_and_unwraps() {
        assert!(close(pitch(10.0), -10.0)); // looking down
        assert!(close(pitch(350.0), 10.0)); // wrapped "10 up"
        assert!(close(pitch(-45.0), 45.0));
    }

    #[test]
    fn normalize_range() {
        assert!(close(normalize(540.0), 180.0));
        assert!(close(normalize(-180.0), 180.0));
        assert!(close(normalize(-190.0), 170.0));
    }
}
