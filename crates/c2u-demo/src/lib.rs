//! CS2 demo → [`c2u_scene::Scene`].
//!
//! Wraps the `parser` crate from LaihoE/demoparser (the engine behind the
//! `demoparser2` Python package), pulls out per-tick player state and the game
//! events we care about, and converts everything to UE5 space.

use ahash::AHashMap;
use c2u_scene::{Event, Meta, PlayerTrack, Scene, Value, coords};
use demoparser::first_pass::parser_settings::{ParserInputs, rm_user_friendly_names};
use demoparser::parse_demo::{DemoOutput, Parser, ParsingMode};
use demoparser::second_pass::game_events::GameEvent;
use demoparser::second_pass::parser_settings::create_huffman_lookup_table;
use demoparser::second_pass::variants::{VarVec, Variant};
use std::collections::BTreeMap;
use std::path::Path;

mod shutter_breaks;

#[cfg(test)]
mod breakable_probe;
#[cfg(test)]
mod model_probe;

/// CS2 servers (and so demos) always run at 64 ticks per second.
pub const CS2_TICK_RATE: f32 = 64.0;

const AGENT_DEF_PROP: &str = "CCSPlayerController.m_nPawnCharacterDefIndex";
const PAWN_MODEL_PROP: &str = "CCSPlayerPawn.CBodyComponentBaseAnimGraph.m_hModel";

/// Per-tick player properties requested from the parser (demoparser "friendly" names).
const PLAYER_PROPS: &[&str] = &[
    "X",
    "Y",
    "Z",
    "velocity_X",
    "velocity_Y",
    "velocity_Z",
    "yaw",
    "pitch",
    "duck_amount",
    "health",
    "armor_value",
    "is_alive",
    "is_airborne",
    "is_scoped",
    "is_walking",
    "team_num",
    "active_weapon_name",
    "buttons",
    "is_in_reload",
    "holding_look_at_weapon",
    "active_weapon_ammo",
    AGENT_DEF_PROP,
    PAWN_MODEL_PROP,
    "item_def_idx",
    "weapon_skin_id",
    "weapon_paint_seed",
    "weapon_float",
    "weapon_stickers",
    "fall_back_stat_track",
    "glove_item_idx",
    "glove_paint_id",
    "glove_paint_seed",
    "glove_paint_float",
];

/// Game events kept in the scene. Everything a renderer might want to show;
/// noisy bookkeeping events (economy, chat, …) are left out.
const EVENTS: &[&str] = &[
    "round_start",
    "round_freeze_end",
    "round_end",
    "round_officially_ended",
    "player_death",
    "player_hurt",
    "player_blind",
    "player_jump",
    "weapon_fire",
    "weapon_reload",
    "weapon_zoom",
    "bullet_impact",
    "break_prop",
    "break_breakable",
    "broken_breakable",
    "door_break",
    "hegrenade_detonate",
    "flashbang_detonate",
    "smokegrenade_detonate",
    "smokegrenade_expired",
    "decoy_started",
    "decoy_detonate",
    "inferno_startburn",
    "inferno_expire",
    "bomb_beginplant",
    "bomb_abortplant",
    "bomb_planted",
    "bomb_defused",
    "bomb_exploded",
    "bomb_pickup",
    "bomb_dropped",
];

#[derive(Debug, thiserror::Error)]
pub enum DemoError {
    #[error("cannot read demo file: {0}")]
    Io(#[from] std::io::Error),
    #[error("demo parser error: {0}")]
    Parse(String),
    #[error("parser output has no `{0}` column (has: {1}); the parser API may have changed")]
    MissingColumn(&'static str, String),
}

/// Parses `path` and builds a complete scene.
pub fn load_scene(path: &Path) -> Result<Scene, DemoError> {
    let bytes = std::fs::read(path)?;
    // Two passes: the parser skips per-tick player rows whenever events are
    // requested (second_pass/collect_data.rs), so ticks and events are separate runs.
    let ticks = run_parser(&bytes, Pass::Ticks)?;
    let events = run_parser(&bytes, Pass::Events)?;
    let source_demo = path
        .file_name()
        .map(|n| n.to_string_lossy().into_owned())
        .unwrap_or_default();
    build_scene(&ticks, &events, &bytes, source_demo)
}

enum Pass {
    Ticks,
    Events,
}

fn run_parser(bytes: &[u8], pass: Pass) -> Result<DemoOutput, DemoError> {
    let friendly: Vec<String> = match pass {
        Pass::Ticks => PLAYER_PROPS.iter().map(|s| s.to_string()).collect(),
        Pass::Events => vec![],
    };
    let wanted_events = match pass {
        Pass::Ticks => vec![],
        Pass::Events => EVENTS.iter().map(|s| s.to_string()).collect(),
    };
    let huf = create_huffman_lookup_table();
    let inputs = parser_inputs(&friendly, wanted_events, &huf)?;
    let mut parser = Parser::new(inputs, ParsingMode::Normal);
    parser.parse_demo(bytes).map_err(|e| DemoError::Parse(e.to_string()))
}

fn parser_inputs<'a>(
    friendly: &Vec<String>,
    wanted_events: Vec<String>,
    huf: &'a Vec<(u8, u8)>,
) -> Result<ParserInputs<'a>, DemoError> {
    let real = rm_user_friendly_names(friendly).map_err(|e| DemoError::Parse(e.to_string()))?;
    // Lets the parser report columns under the friendly names we asked for.
    let real_name_to_og_name: AHashMap<String, String> =
        real.iter().cloned().zip(friendly.iter().cloned()).collect();

    Ok(ParserInputs {
        real_name_to_og_name,
        wanted_players: vec![],
        wanted_player_props: real,
        wanted_other_props: vec![],
        wanted_prop_states: AHashMap::default(),
        wanted_ticks: vec![],
        wanted_events,
        parse_ents: true,
        parse_projectiles: false,
        parse_grenades: false,
        parse_weapons: false,
        vector_props_as_lists: false,
        only_header: false,
        only_convars: false,
        huffman_lookup_table: huf,
        order_by_steamid: false,
        list_props: false,
        fallback_bytes: None,
    })
}

fn build_scene(ticks: &DemoOutput, events: &DemoOutput, bytes: &[u8], source_demo: String) -> Result<Scene, DemoError> {
    let header = ticks.header.as_ref().or(events.header.as_ref());
    let map_name = header
        .and_then(|h| h.get("map_name").cloned())
        .unwrap_or_else(|| "unknown".into());
    let server_name = header.and_then(|h| h.get("server_name").cloned());

    let mut scene = Scene::new(Meta {
        map_name,
        tick_rate: CS2_TICK_RATE,
        first_tick: 0,
        last_tick: 0,
        source_demo,
        server_name,
        generator: format!("c2u {}", env!("CARGO_PKG_VERSION")),
    });

    let cols = Columns::new(ticks);
    build_players(&cols, &mut scene)?;
    scene.events = convert_events(&events.game_events);
    scene.events.extend(shutter_breaks::recover(bytes, &scene.meta.map_name, &scene.events));
    scene.events.sort_by_key(|e| e.tick);

    let ticks = scene
        .players
        .iter()
        .flat_map(|p| p.ticks.iter().copied())
        .chain(scene.events.iter().map(|e| e.tick));
    let (min, max) = ticks.fold((i32::MAX, i32::MIN), |(lo, hi), t| (lo.min(t), hi.max(t)));
    if min <= max {
        scene.meta.first_tick = min;
        scene.meta.last_tick = max;
    }
    Ok(scene)
}

/// Columns of the parser's flat player table (one row per player per tick),
/// looked up by friendly name.
struct Columns<'a> {
    by_name: AHashMap<&'a str, &'a VarVec>,
}

impl<'a> Columns<'a> {
    fn new(out: &'a DemoOutput) -> Self {
        let mut by_name = AHashMap::default();
        for info in &out.prop_controller.prop_infos {
            if let Some(Some(data)) = out.df.get(&info.id).map(|c| c.data.as_ref()) {
                by_name.insert(info.prop_friendly_name.as_str(), data);
            }
        }
        Columns { by_name }
    }

    fn get(&self, name: &'static str) -> Option<&'a VarVec> {
        self.by_name.get(name).copied()
    }

    fn require(&self, name: &'static str) -> Result<&'a VarVec, DemoError> {
        self.get(name).ok_or_else(|| {
            let mut have: Vec<&str> = self.by_name.keys().copied().collect();
            have.sort();
            DemoError::MissingColumn(name, have.join(", "))
        })
    }
}

fn num(col: Option<&VarVec>, row: usize) -> Option<f64> {
    match col? {
        VarVec::F32(v) => v.get(row).copied().flatten().map(f64::from),
        VarVec::I32(v) => v.get(row).copied().flatten().map(f64::from),
        VarVec::U32(v) => v.get(row).copied().flatten().map(f64::from),
        VarVec::U64(v) => v.get(row).copied().flatten().map(|x| x as f64),
        VarVec::Bool(v) => v.get(row).copied().flatten().map(|b| if b { 1.0 } else { 0.0 }),
        _ => None,
    }
}

fn boolean(col: Option<&VarVec>, row: usize) -> Option<bool> {
    num(col, row).map(|x| x != 0.0)
}

fn string(col: Option<&VarVec>, row: usize) -> Option<&str> {
    match col? {
        VarVec::String(v) => v.get(row).and_then(|s| s.as_deref()),
        VarVec::StrDict(d) => d.get(row),
        _ => None,
    }
}

fn u64_at(col: &VarVec, row: usize) -> Option<u64> {
    match col {
        VarVec::U64(v) => v.get(row).copied().flatten(),
        _ => num(Some(col), row).map(|x| x as u64),
    }
}

fn unsigned_at(col: &VarVec, row: usize) -> Option<u32> {
    let value = num(Some(col), row)?;
    (value.fract() == 0.0 && (0.0..=f64::from(u32::MAX)).contains(&value))
        .then_some(value as u32)
}

fn wear_at(col: &VarVec, row: usize) -> Option<f32> {
    num(Some(col), row)
        .filter(|value| (0.0..=1.0).contains(value))
        .map(|value| value as f32)
}

fn build_players(cols: &Columns, scene: &mut Scene) -> Result<(), DemoError> {
    let tick_col = cols.require("tick")?;
    let steamid_col = cols.require("steamid")?;
    let name_col = cols.get("name");
    let rows = match tick_col {
        VarVec::I32(v) => v.len(),
        _ => return Err(DemoError::MissingColumn("tick", "a non-i32 `tick` column".into())),
    };

    let (x, y, z) = (cols.get("X"), cols.get("Y"), cols.get("Z"));
    let (vx, vy, vz) = (cols.get("velocity_X"), cols.get("velocity_Y"), cols.get("velocity_Z"));
    let (yaw, pitch, duck) = (cols.get("yaw"), cols.get("pitch"), cols.get("duck_amount"));
    let (health, armor) = (cols.get("health"), cols.get("armor_value"));
    let (alive, airborne) = (cols.get("is_alive"), cols.get("is_airborne"));
    let (scoped, walking) = (cols.get("is_scoped"), cols.get("is_walking"));
    let (team, weapon) = (cols.get("team_num"), cols.get("active_weapon_name"));
    let buttons = cols.get("buttons");
    let reloading = cols.get("is_in_reload");
    let holding_look_at_weapon = cols.get("holding_look_at_weapon");
    let clip_ammo = cols.get("active_weapon_ammo");
    let agent_def_index = cols.get(AGENT_DEF_PROP);
    let pawn_model = cols.get(PAWN_MODEL_PROP);
    let weapon_def_index = cols.get("item_def_idx");
    let weapon_paint_kit = cols.get("weapon_skin_id");
    let weapon_paint_seed = cols.get("weapon_paint_seed");
    let weapon_wear = cols.get("weapon_float");
    let weapon_stattrak = cols.get("fall_back_stat_track");
    let weapon_stickers = cols.get("weapon_stickers");
    let glove_def_index = cols.get("glove_item_idx");
    let glove_paint_kit = cols.get("glove_paint_id");
    let glove_paint_seed = cols.get("glove_paint_seed");
    let glove_wear = cols.get("glove_paint_float");

    // Bots all have steamid 0, so key players by (steamid, name).
    let mut index: AHashMap<(u64, String), usize> = AHashMap::default();
    let mut weapon_ids: AHashMap<String, i16> = AHashMap::default();
    let f = |c, r| num(c, r).unwrap_or(0.0) as f32;

    for row in 0..rows {
        let Some(tick) = num(Some(tick_col), row).map(|t| t as i32) else { continue };
        let steamid = u64_at(steamid_col, row).unwrap_or(0);
        let name = string(name_col, row).unwrap_or("").to_string();

        let slot = *index.entry((steamid, name.clone())).or_insert_with(|| {
            scene.players.push(PlayerTrack { steamid, name, ..Default::default() });
            scene.players.len() - 1
        });
        let p = &mut scene.players[slot];
        // The parser can emit the same tick twice around full-packet boundaries.
        if p.ticks.last().is_some_and(|&last| last >= tick) {
            continue;
        }

        p.ticks.push(tick);
        p.position.push(coords::vector([f(x, row), f(y, row), f(z, row)]));
        p.velocity.push(coords::vector([f(vx, row), f(vy, row), f(vz, row)]));
        p.yaw.push(coords::yaw(f(yaw, row)));
        p.pitch.push(coords::pitch(f(pitch, row)));
        p.duck_amount.push(f(duck, row));
        p.health.push(num(health, row).unwrap_or(0.0) as i32);
        p.armor.push(num(armor, row).unwrap_or(0.0) as i32);
        p.alive.push(boolean(alive, row).unwrap_or(false));
        p.airborne.push(boolean(airborne, row).unwrap_or(false));
        p.scoped.push(boolean(scoped, row).unwrap_or(false));
        p.walking.push(boolean(walking, row).unwrap_or(false));
        p.team.push(num(team, row).unwrap_or(0.0) as u8);
        let w = match string(weapon, row) {
            Some(w) if !w.is_empty() => *weapon_ids.entry(w.to_string()).or_insert_with(|| {
                scene.weapons.push(w.to_string());
                (scene.weapons.len() - 1) as i16
            }),
            _ => -1,
        };
        p.weapon.push(w);
        if let Some(buttons) = buttons {
            p.buttons.push(u64_at(buttons, row));
        }
        if let Some(reloading) = reloading {
            p.reloading.push(boolean(Some(reloading), row));
        }
        if let Some(VarVec::Bool(values)) = holding_look_at_weapon {
            p.holding_look_at_weapon.push(values.get(row).copied().flatten());
        }
        if let Some(clip_ammo) = clip_ammo {
            p.clip_ammo.push(num(Some(clip_ammo), row).map(|n| n as i32));
        }
        if let Some(VarVec::U32(indices)) = agent_def_index {
            p.agent_def_index.push(indices.get(row).copied().flatten());
        }
        if let Some(VarVec::U64(handles)) = pawn_model {
            p.agent_model_handle.push(handles.get(row).copied().flatten());
        }
        if let Some(column) = weapon_def_index {
            p.weapon_def_index.push(unsigned_at(column, row).filter(|&id| id != 0));
        }
        if let Some(column) = weapon_paint_kit {
            p.weapon_paint_kit.push(unsigned_at(column, row).filter(|&id| id != 0));
        }
        if let Some(column) = weapon_paint_seed {
            // The parser also supplies zero when the underlying seed attribute is missing.
            p.weapon_paint_seed.push(unsigned_at(column, row).filter(|&seed| seed != 0));
        }
        if let Some(column) = weapon_wear {
            p.weapon_wear.push(wear_at(column, row));
        }
        if let Some(VarVec::I32(values)) = weapon_stattrak {
            p.weapon_stattrak.push(values.get(row).copied().flatten().filter(|&count| count >= 0));
        }
        if let Some(VarVec::Stickers(values)) = weapon_stickers {
            let ids: Vec<_> = values.get(row).into_iter().flatten()
                .map(|sticker| sticker.id)
                .filter(|&id| id != 0)
                .collect();
            p.weapon_stickers.push((!ids.is_empty()).then_some(ids));
        }
        if let Some(column) = glove_def_index {
            p.glove_def_index.push(unsigned_at(column, row).filter(|&id| id != 0));
        }
        if let Some(column) = glove_paint_kit {
            p.glove_paint_kit.push(unsigned_at(column, row).filter(|&id| id != 0));
        }
        if let Some(column) = glove_paint_seed {
            p.glove_paint_seed.push(unsigned_at(column, row));
        }
        if let Some(column) = glove_wear {
            p.glove_wear.push(wear_at(column, row));
        }
    }

    // Drop spectators / casters: keep only tracks that were ever on T or CT.
    scene.players.retain(|p| p.team.iter().any(|&t| t == 2 || t == 3));
    for p in &mut scene.players {
        omit_empty_column(&mut p.agent_model_handle);
        omit_empty_column(&mut p.weapon_def_index);
        omit_empty_column(&mut p.weapon_paint_kit);
        omit_empty_column(&mut p.weapon_paint_seed);
        omit_empty_column(&mut p.weapon_wear);
        omit_empty_column(&mut p.weapon_stattrak);
        omit_empty_column(&mut p.weapon_stickers);
        omit_empty_column(&mut p.glove_def_index);
        omit_empty_column(&mut p.glove_paint_kit);
        omit_empty_column(&mut p.glove_paint_seed);
        omit_empty_column(&mut p.glove_wear);
    }
    Ok(())
}

fn omit_empty_column<T>(values: &mut Vec<Option<T>>) {
    if values.iter().all(Option::is_none) {
        values.clear();
    }
}

fn convert_events(events: &[GameEvent]) -> Vec<Event> {
    events
        .iter()
        .map(|ev| {
            let mut fields = BTreeMap::new();
            let (mut px, mut py, mut pz) = (None, None, None);
            for f in &ev.fields {
                let Some(v) = &f.data else { continue };
                // World positions (x/y/z on detonations, impacts, …) become one UE-space vector.
                match (f.name.as_str(), v) {
                    ("x", Variant::F32(a)) => px = Some(*a),
                    ("y", Variant::F32(a)) => py = Some(*a),
                    ("z", Variant::F32(a)) => pz = Some(*a),
                    // Already in `Event::tick`.
                    ("tick", _) => {}
                    _ => {
                        if let Some(val) = convert_value(v) {
                            fields.insert(f.name.clone(), val);
                        }
                    }
                }
            }
            match (px, py, pz) {
                (Some(x), Some(y), Some(z)) => {
                    fields.insert("position".into(), Value::Vec3(coords::vector([x, y, z])));
                }
                _ => {
                    for (k, v) in [("x", px), ("y", py), ("z", pz)] {
                        if let Some(v) = v {
                            fields.insert(k.into(), Value::Float(v as f64));
                        }
                    }
                }
            }
            Event { tick: ev.tick, name: ev.name.clone(), fields }
        })
        .collect()
}

fn convert_value(v: &Variant) -> Option<Value> {
    Some(match v {
        Variant::Bool(b) => Value::Bool(*b),
        Variant::I32(i) => Value::Int(*i as i64),
        Variant::U32(u) => Value::Int(*u as i64),
        // SteamID64s fit in i64.
        Variant::U64(u) => Value::Int(*u as i64),
        Variant::F32(f) => Value::Float(*f as f64),
        Variant::String(s) => Value::Str(s.clone()),
        Variant::VecXYZ(v) => Value::Vec3(*v),
        _ => return None,
    })
}
