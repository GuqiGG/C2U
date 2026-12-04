//! The map's own light fixtures (lamps, shop lights, ...), read from its entity lump.
//!
//! Source2Viewer's glTF export only carries the sun, so the light entities are read
//! from the decompiled entity lump (`maps/<map>/entities/default_ents.vents_c`) and
//! written as `<map>_lights.json` next to the map glTF, in C2U scene space (same
//! convention as players: centimetres, X forward / Y right / Z up, see c2u-scene).

use serde::Serialize;
use std::collections::HashMap;

/// One light, ready for the UE side.
#[derive(Debug, Clone, PartialEq, Serialize)]
pub struct MapLight {
    /// "point", "spot" or "rect".
    pub kind: &'static str,
    /// cm, scene space.
    pub position: [f32; 3],
    /// Unreal rotator (pitch, yaw, roll) in degrees; the light shines along its +X.
    pub rotation: [f32; 3],
    /// Linear RGB (ignored when `temperature` is set).
    pub color: [f32; 3],
    /// Kelvin, when the light is authored by colour temperature.
    pub temperature: Option<f32>,
    /// Luminous power, lumens.
    pub lumens: f32,
    /// Attenuation radius, cm.
    pub range: f32,
    /// Emitter size, cm: rect width/height, or source radius (x) for point/spot.
    pub size: [f32; 2],
    /// Spot cone half-angles, degrees.
    pub inner_angle: f32,
    pub outer_angle: f32,
    pub cast_shadows: bool,
}

const INCH_TO_CM: f32 = 2.54;

/// Parses a decompiled entity lump (`.vents`, KeyValues text: blocks separated by
/// `====N====`, one `key value` per line) and returns its enabled light entities.
pub fn parse_lights(vents: &str) -> Vec<MapLight> {
    split_entities(vents).iter().filter_map(to_light).collect()
}

fn split_entities(text: &str) -> Vec<HashMap<String, String>> {
    let mut out = Vec::new();
    let mut current: HashMap<String, String> = HashMap::new();
    for line in text.lines() {
        let line = line.trim();
        if line.starts_with("====") && line.ends_with("====") {
            if !current.is_empty() {
                out.push(std::mem::take(&mut current));
            }
            continue;
        }
        let Some((key, value)) = line.split_once(char::is_whitespace) else { continue };
        current.insert(key.to_string(), value.trim().to_string());
    }
    if !current.is_empty() {
        out.push(current);
    }
    out
}

fn text(e: &HashMap<String, String>, key: &str) -> Option<String> {
    e.get(key).map(|v| v.trim_matches('"').to_string())
}

fn number(e: &HashMap<String, String>, key: &str) -> Option<f32> {
    text(e, key)?.parse().ok()
}

fn vector(e: &HashMap<String, String>, key: &str) -> Option<Vec<f32>> {
    let v = e.get(key)?.trim();
    let inner = v.strip_prefix('[')?.strip_suffix(']')?;
    inner.split(',').map(|x| x.trim().parse().ok()).collect()
}

fn srgb_to_linear(c: f32) -> f32 {
    let c = c / 255.0;
    if c <= 0.04045 { c / 12.92 } else { ((c + 0.055) / 1.055).powf(2.4) }
}

fn to_light(e: &HashMap<String, String>) -> Option<MapLight> {
    let class = text(e, "classname")?;
    if !matches!(class.as_str(), "light_omni2" | "light_rect" | "light_barn") {
        return None;
    }
    if text(e, "enabled").is_some_and(|v| v == "false" || v == "0") {
        return None;
    }

    let origin = vector(e, "origin")?;
    let angles = vector(e, "angles").unwrap_or_else(|| vec![0.0; 3]);
    let size = vector(e, "size_params").unwrap_or_else(|| vec![0.0, 0.0]);
    let lumens = number(e, "brightness_lumens")? * number(e, "brightnessscale").unwrap_or(1.0);
    let outer = number(e, "outer_angle").unwrap_or(180.0);
    let inner = number(e, "inner_angle").unwrap_or(outer);

    let kind = match class.as_str() {
        "light_omni2" if outer < 179.0 => "spot",
        "light_omni2" => "point",
        _ => "rect",
    };

    // Same mapping as c2u-scene's coords: Source (x, y, z) inch -> (x, -y, z) cm, and
    // mirroring Y flips the sign of pitch (Source: positive = down) and yaw.
    let position = [origin[0] * INCH_TO_CM, -origin[1] * INCH_TO_CM, origin[2] * INCH_TO_CM];
    let rotation = [-angles[0], -angles[1], -angles.get(2).copied().unwrap_or(0.0)];

    let rgb = vector(e, "color").unwrap_or_else(|| vec![255.0; 3]);
    let by_temperature = text(e, "colormode").is_some_and(|m| m == "1");

    Some(MapLight {
        kind,
        position,
        rotation,
        color: [srgb_to_linear(rgb[0]), srgb_to_linear(rgb[1]), srgb_to_linear(rgb[2])],
        temperature: if by_temperature { number(e, "colortemperature") } else { None },
        lumens,
        range: number(e, "range").unwrap_or(512.0) * INCH_TO_CM,
        size: [size[0] * INCH_TO_CM, size.get(1).copied().unwrap_or(size[0]) * INCH_TO_CM],
        inner_angle: inner.min(outer),
        outer_angle: outer,
        cast_shadows: text(e, "castshadows").is_none_or(|v| v != "0"),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    const SAMPLE: &str = r#"====0====
classname                      "worldspawn"
====1====
brightness_lumens              1200.0
brightnessscale                1.0
outer_angle                    180.0
inner_angle                    99.6
colortemperature               3061.0
colormode                      "1"
color                          [ 255, 179, 114 ]
range                          900.0
castshadows                    "2"
size_params                    [ 2.0, 2.0, 1.0 ]
enabled                        true
origin                         [ -1072.0, -122.0, 75.0 ]
angles                         [ 90.0, 0.0, 0.0 ]
classname                      "light_omni2"
====2====
brightness_lumens              408.0
color                          [ 212, 111, 86 ]
colormode                      "0"
range                          100.0
size_params                    [ 16.0, 8.0, 0.15 ]
origin                         [ 10.0, 20.0, 30.0 ]
angles                         [ 89.999985, 90.0, 0.0 ]
classname                      "light_rect"
====3====
brightness_lumens              50.0
outer_angle                    40.0
inner_angle                    20.0
enabled                        false
origin                         [ 0, 0, 0 ]
classname                      "light_omni2"
====4====
brightness_lumens              50.0
outer_angle                    40.0
inner_angle                    20.0
castshadows                    "0"
origin                         [ 0, 0, 0 ]
classname                      "light_omni2"
"#;

    #[test]
    fn parses_lights_into_scene_space() {
        let lights = parse_lights(SAMPLE);
        assert_eq!(lights.len(), 3, "worldspawn and the disabled light are skipped");

        let lamp = &lights[0];
        assert_eq!(lamp.kind, "point");
        assert_eq!(lamp.position, [-1072.0 * 2.54, 122.0 * 2.54, 75.0 * 2.54]);
        assert_eq!(lamp.rotation[0], -90.0); // pointing down: UE pitch -90
        assert_eq!(lamp.temperature, Some(3061.0));
        assert_eq!(lamp.lumens, 1200.0);
        assert!((lamp.range - 2286.0).abs() < 1e-3);
        assert!(lamp.cast_shadows);

        let rect = &lights[1];
        assert_eq!(rect.kind, "rect");
        assert_eq!(rect.temperature, None);
        assert_eq!(rect.size, [16.0 * 2.54, 8.0 * 2.54]);
        assert_eq!(rect.rotation[1], -90.0);
        assert!(rect.color[0] > rect.color[1] && rect.color[1] > rect.color[2]);

        let spot = &lights[2];
        assert_eq!(spot.kind, "spot");
        assert_eq!((spot.inner_angle, spot.outer_angle), (20.0, 40.0));
        assert!(!spot.cast_shadows);
    }
}

