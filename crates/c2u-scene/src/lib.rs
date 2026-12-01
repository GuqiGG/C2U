//! The C2U scene format.
//!
//! This is the contract between the Rust side (demo → scene) and the UE5 plugin
//! (scene → actors + Level Sequence). Everything in a [`Scene`] is already in
//! **UE5 space**: centimetres, X forward / Y right / Z up (left-handed), angles
//! in degrees using UE's sign conventions. See [`coords`] for the conversion.
//!
//! Per-player data is stored column-wise ([`PlayerTrack`]): every `Vec` in a
//! track has one entry per sampled tick. That keeps files small (no repeated
//! keys) and maps directly onto UE animation curves.
//!
//! On disk a scene is MessagePack with named fields (`.c2u`) or JSON for
//! debugging (`.json`); see [`write`] and [`read`].

pub mod coords;

use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::path::Path;

/// Value of [`Scene::format`]; lets readers reject unrelated files early.
pub const FORMAT_TAG: &str = "c2u-scene";
/// Bump on any breaking schema change. The UE plugin checks this.
pub const FORMAT_VERSION: u32 = 1;

/// A whole converted demo.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Scene {
    pub format: String,
    pub version: u32,
    pub meta: Meta,
    /// Lookup table for [`PlayerTrack::weapon`] (e.g. `"AK-47"`).
    pub weapons: Vec<String>,
    pub players: Vec<PlayerTrack>,
    /// Game events sorted by tick.
    pub events: Vec<Event>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Meta {
    /// e.g. `"de_mirage"`.
    pub map_name: String,
    /// Server ticks per second (64 for CS2).
    pub tick_rate: f32,
    pub first_tick: i32,
    pub last_tick: i32,
    /// File name of the source demo (no directory).
    pub source_demo: String,
    pub server_name: Option<String>,
    /// e.g. `"c2u 0.1.0"`.
    pub generator: String,
}

/// One player's state over time. All vectors have the same length as `ticks`.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct PlayerTrack {
    pub steamid: u64,
    pub name: String,
    pub ticks: Vec<i32>,
    /// Feet position, cm.
    pub position: Vec<[f32; 3]>,
    /// cm/s.
    pub velocity: Vec<[f32; 3]>,
    /// View yaw, degrees, UE convention.
    pub yaw: Vec<f32>,
    /// View pitch, degrees, UE convention (positive = looking up).
    pub pitch: Vec<f32>,
    /// 0.0 standing … 1.0 fully crouched.
    pub duck_amount: Vec<f32>,
    pub health: Vec<i32>,
    pub armor: Vec<i32>,
    pub alive: Vec<bool>,
    pub airborne: Vec<bool>,
    pub scoped: Vec<bool>,
    pub walking: Vec<bool>,
    /// 2 = T, 3 = CT, other values = spectator/unassigned.
    pub team: Vec<u8>,
    /// Index into [`Scene::weapons`], or -1 for none.
    pub weapon: Vec<i16>,
}

impl PlayerTrack {
    pub fn len(&self) -> usize {
        self.ticks.len()
    }

    pub fn is_empty(&self) -> bool {
        self.ticks.is_empty()
    }
}

/// A game event (`player_death`, `weapon_fire`, `smokegrenade_detonate`, …).
///
/// Fields are kept generic so new event types need no schema change. Events
/// that carry a world position have it in the `position` field, in UE space.
/// Other fields are passed through from the game as-is (e.g. `player_death`'s
/// `distance` is still in Source units).
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Event {
    pub tick: i32,
    pub name: String,
    pub fields: BTreeMap<String, Value>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(untagged)]
pub enum Value {
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(String),
    Vec3([f32; 3]),
}

impl Scene {
    pub fn new(meta: Meta) -> Self {
        Scene {
            format: FORMAT_TAG.to_string(),
            version: FORMAT_VERSION,
            meta,
            weapons: Vec::new(),
            players: Vec::new(),
            events: Vec::new(),
        }
    }

    /// Checks the invariants readers rely on.
    pub fn validate(&self) -> Result<(), SceneError> {
        if self.format != FORMAT_TAG {
            return Err(SceneError::Invalid(format!("not a C2U scene (format = {:?})", self.format)));
        }
        if self.version != FORMAT_VERSION {
            return Err(SceneError::Invalid(format!(
                "unsupported version {} (expected {FORMAT_VERSION})",
                self.version
            )));
        }
        for p in &self.players {
            let n = p.ticks.len();
            let lens = [
                ("position", p.position.len()),
                ("velocity", p.velocity.len()),
                ("yaw", p.yaw.len()),
                ("pitch", p.pitch.len()),
                ("duck_amount", p.duck_amount.len()),
                ("health", p.health.len()),
                ("armor", p.armor.len()),
                ("alive", p.alive.len()),
                ("airborne", p.airborne.len()),
                ("scoped", p.scoped.len()),
                ("walking", p.walking.len()),
                ("team", p.team.len()),
                ("weapon", p.weapon.len()),
            ];
            for (col, len) in lens {
                if len != n {
                    return Err(SceneError::Invalid(format!(
                        "player {} ({}): column `{col}` has {len} rows, `ticks` has {n}",
                        p.name, p.steamid
                    )));
                }
            }
            if p.ticks.windows(2).any(|w| w[0] >= w[1]) {
                return Err(SceneError::Invalid(format!("player {}: ticks not strictly increasing", p.name)));
            }
            if let Some(&w) = p.weapon.iter().find(|&&w| w < -1 || w >= self.weapons.len() as i16) {
                return Err(SceneError::Invalid(format!("player {}: weapon index {w} out of range", p.name)));
            }
        }
        if self.events.windows(2).any(|w| w[0].tick > w[1].tick) {
            return Err(SceneError::Invalid("events not sorted by tick".into()));
        }
        Ok(())
    }
}

#[derive(Debug, thiserror::Error)]
pub enum SceneError {
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
    #[error("JSON error: {0}")]
    Json(#[from] serde_json::Error),
    #[error("MessagePack encode error: {0}")]
    Encode(#[from] rmp_serde::encode::Error),
    #[error("MessagePack decode error: {0}")]
    Decode(#[from] rmp_serde::decode::Error),
    #[error("invalid scene: {0}")]
    Invalid(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FileFormat {
    /// Compact binary, the default (`.c2u`).
    MessagePack,
    /// Human-readable, for debugging (`.json`).
    Json,
}

impl FileFormat {
    /// `.json` → JSON, anything else → MessagePack.
    pub fn from_path(path: &Path) -> Self {
        match path.extension().and_then(|e| e.to_str()) {
            Some(e) if e.eq_ignore_ascii_case("json") => FileFormat::Json,
            _ => FileFormat::MessagePack,
        }
    }
}

pub fn write(scene: &Scene, path: &Path) -> Result<(), SceneError> {
    scene.validate()?;
    let bytes = match FileFormat::from_path(path) {
        // Named fields so the C++ reader can look things up by key.
        FileFormat::MessagePack => rmp_serde::to_vec_named(scene)?,
        FileFormat::Json => serde_json::to_vec(scene)?,
    };
    std::fs::write(path, bytes)?;
    Ok(())
}

pub fn read(path: &Path) -> Result<Scene, SceneError> {
    let bytes = std::fs::read(path)?;
    let scene: Scene = match FileFormat::from_path(path) {
        FileFormat::MessagePack => rmp_serde::from_slice(&bytes)?,
        FileFormat::Json => serde_json::from_slice(&bytes)?,
    };
    scene.validate()?;
    Ok(scene)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Scene {
        let mut s = Scene::new(Meta {
            map_name: "de_test".into(),
            tick_rate: 64.0,
            first_tick: 0,
            last_tick: 1,
            source_demo: "test.dem".into(),
            server_name: None,
            generator: "test".into(),
        });
        s.weapons.push("AK-47".into());
        s.players.push(PlayerTrack {
            steamid: 76561198000000000,
            name: "p1".into(),
            ticks: vec![0, 1],
            position: vec![[0.0; 3], [2.54, -2.54, 0.0]],
            velocity: vec![[0.0; 3]; 2],
            yaw: vec![0.0, 90.0],
            pitch: vec![0.0; 2],
            duck_amount: vec![0.0; 2],
            health: vec![100; 2],
            armor: vec![0; 2],
            alive: vec![true; 2],
            airborne: vec![false; 2],
            scoped: vec![false; 2],
            walking: vec![false; 2],
            team: vec![2; 2],
            weapon: vec![0, -1],
        });
        let mut fields = BTreeMap::new();
        fields.insert("headshot".into(), Value::Bool(true));
        fields.insert("weapon".into(), Value::Str("ak47".into()));
        fields.insert("position".into(), Value::Vec3([1.0, 2.0, 3.0]));
        s.events.push(Event { tick: 1, name: "player_death".into(), fields });
        s
    }

    #[test]
    fn roundtrip_both_formats() {
        let dir = std::env::temp_dir().join(format!("c2u-scene-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let s = sample();
        for name in ["a.c2u", "a.json"] {
            let p = dir.join(name);
            write(&s, &p).unwrap();
            assert_eq!(read(&p).unwrap(), s, "{name}");
        }
        std::fs::remove_dir_all(&dir).ok();
    }

    #[test]
    fn validate_catches_ragged_columns() {
        let mut s = sample();
        s.players[0].yaw.pop();
        assert!(s.validate().is_err());
    }

    #[test]
    fn validate_catches_bad_weapon_index() {
        let mut s = sample();
        s.players[0].weapon[0] = 5;
        assert!(s.validate().is_err());
    }
}
