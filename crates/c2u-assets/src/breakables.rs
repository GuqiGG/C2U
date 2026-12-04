//! Render instances for authored destructible props, beside the exact glTF they index.
//!
//! Source2Viewer copies the entity metadata onto each exported mesh holder. Group by
//! Hammer ID, since multiple props can reuse a mesh and one prop can have several meshes.

use serde::Serialize;
use serde_json::Value;
use std::collections::{BTreeMap, BTreeSet};

const VIP_COVER: &str = "models/props/de_mirage/wall_hole_cover_sheetmetal.vmdl";
const LADDER_COVER: &str = "models/props/de_mirage/wall_hole_b_cover_sheetmetal.vmdl";
const MARKET_SHUTTER: &str = "models/props/de_mirage/shutter_window_l_breakable.vmdl";
const SAUCE_BOTTLE: &str =
    "models/de_mirage/food/magixx_sauce_01a/magixx_sauce_bottle_breakable_01a.vmdl";
const MARKET_SHUTTER_RIGHT: &str = "models/props/de_mirage/shutter_window_r_remainder.vmdl";

#[derive(Serialize)]
pub(crate) struct BreakableManifest<'a> {
    version: u32,
    breakables: Vec<Breakable<'a>>,
    hidden_nodes: Vec<usize>,
}

#[derive(Serialize)]
struct Breakable<'a> {
    id: &'a str,
    source_id: Option<u64>,
    kind: &'static str,
    classname: &'a str,
    model: &'a str,
    position: [f64; 3],
    nodes: Vec<usize>,
    fragment_nodes: Vec<usize>,
    reveal_nodes: Vec<usize>,
}

pub(crate) fn collect<'a>(gltf: &'a Value, vents: &str) -> BreakableManifest<'a> {
    let mut groups = BTreeMap::<&str, (&Value, Vec<usize>)>::new();
    let mut disabled_targets = BTreeMap::<&str, Vec<usize>>::new();
    let mut disabled_right_shutter = Vec::new();
    let mut manifest = BreakableManifest {
        version: 1,
        breakables: Vec::new(),
        hidden_nodes: Vec::new(),
    };
    let Some(nodes) = gltf["nodes"].as_array() else {
        return manifest;
    };
    let (authored_breaks, outputs) = break_outputs(vents);

    // A model's failed or unused export may leave unreachable nodes with the same name.
    let scene = gltf["scene"].as_u64().unwrap_or(0) as usize;
    let mut queue: Vec<_> = node_indices(&gltf["scenes"][scene]["nodes"]).collect();
    let mut visited = BTreeSet::new();
    while let Some(index) = queue.pop() {
        let Some(node) = nodes.get(index) else {
            continue;
        };
        if !visited.insert(index) {
            continue;
        }
        queue.extend(node_indices(&node["children"]));
    }
    for index in visited {
        let node = &nodes[index];
        if !node["mesh"].is_u64() {
            continue;
        }
        let extra = &node["extras"];
        if extra["StartDisabled"].as_bool() == Some(true) {
            if let Some(target) = extra["targetname"].as_str().filter(|s| !s.is_empty()) {
                disabled_targets.entry(target).or_default().push(index);
            }
            if extra["model"].as_str() == Some(MARKET_SHUTTER_RIGHT) {
                disabled_right_shutter.push(index);
            }
        } else if let Some(id) = extra["hammerUniqueId"].as_str().filter(|s| !s.is_empty()) {
            groups
                .entry(id)
                .or_insert_with(|| (extra, Vec::new()))
                .1
                .push(index);
        }
    }

    let mut saw_market_reveal = false;
    for (id, (extra, instance_nodes)) in groups {
        let Some(classname) = extra["classname"].as_str() else {
            continue;
        };
        let Some(model) = extra["model"].as_str().filter(|s| !s.is_empty()) else {
            continue;
        };
        let kind = match (classname, model) {
            ("prop_dynamic", VIP_COVER | LADDER_COVER) => "metal",
            ("prop_dynamic", MARKET_SHUTTER) => "wood",
            // The local map authors six independent physics instances of this exact model.
            ("prop_physics_multiplayer", SAUCE_BOTTLE) => "generic",
            ("prop_dynamic" | "prop_physics" | "prop_physics_multiplayer", _)
                if authored_breaks.contains(id) =>
            {
                "generic"
            }
            ("func_breakable", _) => match extra["material"].as_i64() {
                Some(0) => "glass",
                Some(1) => "wood",
                Some(2) => "metal",
                _ => "generic",
            },
            _ => continue,
        };
        let Some([x, y, z]) = vector::<3>(&extra["origin"]) else {
            continue;
        };
        let position = [x * 2.54, -y * 2.54, z * 2.54];
        let fragment_nodes = if matches!(model, VIP_COVER | LADDER_COVER) {
            instance_nodes
                .iter()
                .copied()
                .filter(|&i| {
                    nodes[i]["name"].as_str().is_some_and(|name| {
                        name.rsplit_once('.').is_some_and(|(_, piece)| {
                            piece
                                .strip_prefix("panel")
                                .is_some_and(|n| n.parse::<u32>().is_ok())
                        })
                    })
                })
                .collect::<Vec<_>>()
        } else {
            instance_nodes.clone()
        };
        let reveal_nodes: Vec<_> = outputs
            .get(id)
            .into_iter()
            .flatten()
            .filter_map(|target| disabled_targets.get(target))
            .flatten()
            .copied()
            .collect::<BTreeSet<_>>()
            .into_iter()
            .collect();
        saw_market_reveal |= model == MARKET_SHUTTER && !reveal_nodes.is_empty();
        manifest.breakables.push(Breakable {
            id,
            source_id: extra["compile_source_id"].as_u64(),
            kind,
            classname,
            model,
            position,
            nodes: instance_nodes,
            fragment_nodes,
            reveal_nodes,
        });
    }

    // Source2Viewer also exports the disabled right remainder. Preserve its authored
    // state on the window with a verified left reveal, unless a map revision gives it
    // its own authored Enable output.
    if saw_market_reveal {
        manifest.hidden_nodes = disabled_right_shutter
            .into_iter()
            .filter(|&i| {
                nodes[i]["extras"]["targetname"]
                    .as_str()
                    .is_some_and(|name| {
                        !vents.lines().any(|line| {
                            line.split_whitespace()
                                .take(3)
                                .collect::<Vec<_>>()
                                .get(1..3)
                                == Some(&["Enable", name])
                                && line.trim_start().starts_with('@')
                        })
                    })
            })
            .collect();
    }
    manifest
}

fn node_indices(value: &Value) -> impl Iterator<Item = usize> + '_ {
    value
        .as_array()
        .into_iter()
        .flatten()
        .filter_map(|v| usize::try_from(v.as_u64()?).ok())
}

fn break_outputs(vents: &str) -> (BTreeSet<&str>, BTreeMap<&str, Vec<&str>>) {
    let mut authored_breaks = BTreeSet::new();
    let mut outputs = BTreeMap::new();
    let mut on_break = false;
    let mut id = None;
    let mut targets = Vec::new();
    for line in vents.lines().map(str::trim).chain(std::iter::once("====")) {
        if line.starts_with("====") && line.ends_with("====") {
            if let Some(id) = id.take().filter(|_| on_break) {
                authored_breaks.insert(id);
                outputs.insert(id, std::mem::take(&mut targets));
            }
            on_break = false;
            targets.clear();
            continue;
        }
        let mut fields = line.split_whitespace();
        match (fields.next(), fields.next(), fields.next()) {
            (Some("hammerUniqueId"), Some(value), _) => id = Some(value.trim_matches('"')),
            (Some("@OnBreak"), input, target) => {
                on_break = true;
                if let (Some("Enable"), Some(target)) = (input, target) {
                    targets.push(target.trim_matches('"'));
                }
            }
            _ => {}
        }
    }
    (authored_breaks, outputs)
}

fn vector<const N: usize>(value: &Value) -> Option<[f64; N]> {
    let values = value.as_array()?;
    if values.len() != N {
        return None;
    }
    let mut v = [0.0; N];
    for (dst, src) in v.iter_mut().zip(values) {
        *dst = src.as_f64()?;
    }
    Some(v)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn discovers_authored_candidates_by_instance() {
        let prop = |id: &str, model: &str, origin, disabled| {
            json!({
                "mesh": 0,
                "extras": {
                    "hammerUniqueId": id, "model": model, "origin": origin,
                    "classname": "prop_physics_multiplayer", "StartDisabled": disabled
                }
            })
        };
        let other = "models/ordinary.vmdl";
        let gltf = json!({
            "scenes": [{ "nodes": [0, 1, 2, 3, 4] }],
            "nodes": [
                prop("a", SAUCE_BOTTLE, [1, 2, 3], false),
                prop("b", SAUCE_BOTTLE, [4, 5, 6], false),
                prop("c", other, [0, 0, 0], false),
                prop("d", other, [0, 0, 0], false),
                prop("e", SAUCE_BOTTLE, [0, 0, 0], true),
                prop("unreachable", SAUCE_BOTTLE, [0, 0, 0], false),
            ],
        });
        let vents = "====\nhammerUniqueId c\n@OnBreak Break brush\n====\nhammerUniqueId d\n@OnSpawn Enable brush\n";
        let result = collect(&gltf, vents);
        let candidates: Vec<_> = result
            .breakables
            .iter()
            .map(|b| (b.id, b.nodes.as_slice()))
            .collect();
        assert_eq!(
            candidates,
            vec![("a", &[0][..]), ("b", &[1][..]), ("c", &[2][..])]
        );
        assert_eq!(result.breakables[0].position, [2.54, -5.08, 7.62]);
    }
}
